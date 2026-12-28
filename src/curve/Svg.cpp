#include "curve/Svg.h"

#include "core/Profile.h"
#include "curve/CurveBoolean.h"
#include "curve/CurveMath.h"
#include "curve/Fit.h"
#include "curve/Planar.h"

#ifdef _MSC_VER
// The optimizer reports nanosvg's unreachable code after the header's warning scope ends.
#pragma warning(disable : 4702)
#pragma warning(push, 0)
#pragma warning(disable : 4996)
#endif
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define NANOSVG_IMPLEMENTATION
#include "third_party/nanosvg/nanosvg.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <sstream>

namespace lila::curve
{
namespace
{
/** SVG units (y down) to the plane. */
D3 toPlane(double x, double y, const SvgImportOptions& o, const D2& origin)
{
    double u = (x - origin.x) * o.scale, v = -(y - origin.y) * o.scale;
    switch (o.plane)
    {
    case SvgPlane::XY: return {u, v, 0.0};
    case SvgPlane::XZ: return {u, 0.0, -v};
    case SvgPlane::YZ: return {0.0, v, -u};
    }
    return {u, v, 0.0};
}

D2 fromPlane(const D3& p, SvgPlane plane)
{
    switch (plane)
    {
    case SvgPlane::XY: return {p.x, p.y};
    case SvgPlane::XZ: return {p.x, -p.z};
    case SvgPlane::YZ: return {-p.z, p.y};
    }
    return {p.x, p.y};
}

std::string shortNumber(double v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.6g", std::abs(v) < 1e-9 ? 0.0 : v);
    return buf;
}
D3 planeNormalOf(SvgPlane plane)
{
    return plane == SvgPlane::XY ? D3(0.0, 0.0, 1.0) : plane == SvgPlane::XZ ? D3(0.0, 1.0, 0.0) : D3(1.0, 0.0, 0.0);
}

/** The area a shape covers when drawn, as outlines filling even-odd: its fill by its own rule, joined with its stroke. */
Splines paintedRegion(const SvgShape& shape, const NSVGshape& sh, const SvgImportOptions& o)
{
    const double tolerance = 0.05 * o.scale;
    std::vector<Splines> parts;
    if (sh.fill.type != NSVG_PAINT_NONE)
    {
        Splines fill = shape.curves;
        for (Spline& s : fill) // a fill closes its open paths with a straight side
            if (!s.closed)
            {
                std::vector<Piece> ps = pieces(s);
                ps.push_back(linePiece(ps.back().end(), ps.front().start()));
                s = fromPieces(ps, true, Kind::Bezier);
                vectorHandlesOnLines(s);
            }
        if (!shape.evenOdd && fill.size() > 1)
        {
            CurveBooleanOptions bo;
            bo.normal = planeNormalOf(o.plane);
            bo.nonZero = true;
            bo.tolerance = tolerance * 0.2;
            fill = curveBoolean({fill}, bo).curves;
        }
        if (!fill.empty())
            parts.push_back(std::move(fill));
    }
    if (sh.stroke.type != NSVG_PAINT_NONE && sh.strokeWidth > 0.0f)
    {
        StrokeOptions so;
        so.width = sh.strokeWidth * o.scale;
        so.join = sh.strokeLineJoin == NSVG_JOIN_ROUND ? JoinType::Round : sh.strokeLineJoin == NSVG_JOIN_BEVEL ? JoinType::Square : JoinType::Miter;
        so.cap = sh.strokeLineCap == NSVG_CAP_ROUND ? CapType::Round : sh.strokeLineCap == NSVG_CAP_SQUARE ? CapType::Square : CapType::Butt;
        so.miterLimit = sh.miterLimit;
        so.normal = planeNormalOf(o.plane);
        so.tolerance = tolerance;
        if (Splines stroke = strokeOutline(shape.curves, so).curves; !stroke.empty())
            parts.push_back(std::move(stroke));
    }
    if (parts.empty())
        return {};
    if (parts.size() == 1)
        return std::move(parts.front());
    CurveBooleanOptions bo;
    bo.normal = planeNormalOf(o.plane);
    bo.tolerance = tolerance * 0.2;
    return curveBoolean(parts, bo).curves;
}

/** Every shape joined into one, so overlapping ones don't cancel out where they cross. */
std::vector<SvgShape> joinedShapes(std::vector<SvgShape> shapes, const SvgImportOptions& o)
{
    std::vector<Splines> parts;
    for (SvgShape& s : shapes)
        parts.push_back(std::move(s.curves));
    CurveBooleanOptions bo;
    bo.normal = planeNormalOf(o.plane);
    bo.tolerance = 0.01 * o.scale;
    SvgShape out;
    out.id = shapes.front().id;
    out.evenOdd = true;
    out.curves = curveBoolean(parts, bo).curves;
    std::vector<SvgShape> one;
    if (!out.curves.empty())
        one.push_back(std::move(out));
    return one;
}
} // namespace

const char* svgPlaneName(SvgPlane p)
{
    switch (p)
    {
    case SvgPlane::XY: return "xy";
    case SvgPlane::XZ: return "xz";
    case SvgPlane::YZ: return "yz";
    }
    return "xy";
}

bool parseSvgPlane(std::string_view name, SvgPlane* out)
{
    for (SvgPlane p : {SvgPlane::XY, SvgPlane::XZ, SvgPlane::YZ})
        if (name == svgPlaneName(p))
        {
            *out = p;
            return true;
        }
    return false;
}

SvgDocument readSvg(std::string text, const SvgImportOptions& o)
{
    LILA_ZONE();

    SvgDocument doc;
    if (text.find("<svg") == std::string::npos)
    {
        doc.warnings.push_back("not an SVG document");
        return doc;
    }
    for (const char* unsupported : {"<text", "<use", "<image"})
        if (text.find(unsupported) != std::string::npos)
            doc.warnings.push_back(std::string("skipped ") + (unsupported + 1) + " elements (only shapes and paths come in)");
    NSVGimage* img = nsvgParse(text.data(), "px", 96.0f);
    if (!img)
    {
        doc.warnings.push_back("could not parse the SVG");
        return doc;
    }
    auto skipped = [&](const NSVGshape* sh) {
        const bool stroked = sh->stroke.type != NSVG_PAINT_NONE && sh->strokeWidth > 0.0f;
        return o.painted && (!(sh->flags & NSVG_FLAGS_VISIBLE) || (sh->fill.type == NSVG_PAINT_NONE && !stroked));
    };
    D2 lo(1e300), hi(-1e300);
    for (NSVGshape* sh = img->shapes; sh; sh = sh->next)
        for (NSVGpath* p = skipped(sh) ? nullptr : sh->paths; p; p = p->next)
            for (int k = 0; k < p->npts; ++k)
            {
                lo = glm::min(lo, D2(p->pts[2 * k], p->pts[2 * k + 1]));
                hi = glm::max(hi, D2(p->pts[2 * k], p->pts[2 * k + 1]));
            }
    D2 origin = o.center && lo.x <= hi.x ? (lo + hi) * 0.5 : D2(0.0);
    double eps = std::max(1e-9, glm::length(hi - lo) * 1e-9);
    int unnamed = 0;
    for (NSVGshape* sh = img->shapes; sh; sh = sh->next)
    {
        if (skipped(sh))
            continue;
        SvgShape shape;
        shape.id = sh->id[0] ? std::string(sh->id) : "path" + std::to_string(++unnamed);
        shape.evenOdd = sh->fillRule == NSVG_FILLRULE_EVENODD;
        for (NSVGpath* p = sh->paths; p; p = p->next)
        {
            int segs = (p->npts - 1) / 3;
            if (segs < 1)
                continue;
            auto pt = [&](int k) { return D2(p->pts[2 * k], p->pts[2 * k + 1]); };
            bool closed = p->closed || glm::length(pt(0) - pt(segs * 3)) <= eps;
            std::vector<Piece> ps;
            for (int s = 0; s < segs; ++s)
            {
                D2 a = pt(3 * s), b = pt(3 * s + 3);
                D2 c1 = pt(3 * s + 1), c2 = pt(3 * s + 2);
                if (glm::length(b - a) <= eps && glm::length(c1 - a) <= eps && glm::length(c2 - a) <= eps)
                    continue;
                ps.push_back({{D4(toPlane(a.x, a.y, o, origin), 1.0), D4(toPlane(c1.x, c1.y, o, origin), 1.0), D4(toPlane(c2.x, c2.y, o, origin), 1.0),
                               D4(toPlane(b.x, b.y, o, origin), 1.0)}});
            }
            if (ps.empty())
                continue;
            if (closed && glm::length(ps.back().end() - ps.front().start()) > eps * o.scale)
                ps.push_back(linePiece(ps.back().end(), ps.front().start()));
            if (closed && ps.size() < 2)
                continue;
            Spline s = fromPieces(ps, closed, Kind::Bezier);
            vectorHandlesOnLines(s);
            if (isValid(s))
                shape.curves.push_back(std::move(s));
        }
        if (o.painted)
            shape.curves = paintedRegion(shape, *sh, o);
        if (!shape.curves.empty())
            doc.shapes.push_back(std::move(shape));
    }
    nsvgDelete(img);
    if (o.painted && doc.shapes.size() > 1)
        doc.shapes = joinedShapes(std::move(doc.shapes), o);
    if (doc.shapes.empty())
        doc.warnings.push_back("the SVG has no paths or shapes");
    return doc;
}

std::string writeSvg(const std::vector<Splines>& curves, const SvgExportOptions& o)
{
    LILA_ZONE();

    double scale = std::max(o.scale, 1e-9);
    std::vector<std::string> paths;
    D2 lo(1e300), hi(-1e300);
    std::vector<std::vector<std::vector<Piece>>> all;
    for (const Splines& group : curves)
    {
        std::vector<std::vector<Piece>> g;
        for (const Spline& s : group)
        {
            if (spanCount(s) == 0)
                continue;
            Spline b = s.kind == Kind::Bezier ? s : toBezier(s, o.tolerance);
            std::vector<Piece> ps = pieces(b);
            for (const Piece& p : ps)
                for (size_t k = 0; k < p.cv.size(); ++k)
                {
                    D2 q = fromPlane(p.point(k), o.plane) / scale;
                    lo = glm::min(lo, D2(q.x, -q.y));
                    hi = glm::max(hi, D2(q.x, -q.y));
                }
            if (!ps.empty())
                g.push_back(std::move(ps));
            if (b.closed && !g.empty())
                g.back().push_back(Piece{}); // marks the loop closed
        }
        all.push_back(std::move(g));
    }
    if (lo.x > hi.x)
        lo = hi = D2(0.0);
    std::ostringstream out;
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out << "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"" << shortNumber(lo.x) << " " << shortNumber(lo.y) << " " << shortNumber(std::max(hi.x - lo.x, 1e-6)) << " "
        << shortNumber(std::max(hi.y - lo.y, 1e-6)) << "\" width=\"" << shortNumber(std::max(hi.x - lo.x, 1e-6)) << "\" height=\"" << shortNumber(std::max(hi.y - lo.y, 1e-6))
        << "\">\n";
    auto P = [&](const D3& p) {
        D2 q = fromPlane(p, o.plane) / scale;
        return shortNumber(q.x) + " " + shortNumber(-q.y);
    };
    for (const auto& g : all)
    {
        std::string d;
        for (const std::vector<Piece>& loop : g)
        {
            bool closed = !loop.empty() && loop.back().cv.empty();
            size_t n = loop.size() - (closed ? 1 : 0);
            if (n == 0)
                continue;
            d += (d.empty() ? "M" : " M") + P(loop[0].start());
            for (size_t k = 0; k < n; ++k)
            {
                Piece c = loop[k].degree() == 3 ? loop[k] : elevate(loop[k], 3);
                if (isStraight(c))
                    d += " L" + P(c.end());
                else
                    d += " C" + P(c.point(1)) + " " + P(c.point(2)) + " " + P(c.end());
            }
            if (closed)
                d += " Z";
        }
        if (!d.empty())
            out << "  <path fill-rule=\"evenodd\" fill=\"black\" stroke=\"none\" d=\"" << d << "\"/>\n";
    }
    out << "</svg>\n";
    return out.str();
}
} // namespace lila::curve
