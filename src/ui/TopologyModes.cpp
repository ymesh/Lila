#include "ui/TopologyTool.h"

#include "ops/Undo.h"
#include "core/Log.h"
#include "core/PrefStore.h"
#include "core/Profile.h"
#include "retopo/Patch.h"
#include "retopo/Retopo.h"
#include "ui/ToolColors.h"
#include "ui/ViewportDisplay.h"
#include "ui/ViewportToolMath.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <numeric>
#include <set>

namespace lila::ui
{
namespace
{
using geo::Index;
using geo::kInvalid;
using retopo::ConstructKind;

constexpr const char* kStripRowsPref = "/topology/stripRows";
constexpr const char* kLoopsRingsPref = "/topology/loopsRings";
constexpr const char* kLoopsInnerPref = "/topology/loopsInner";
/** How near a Loops stroke's end must come back to its start, on screen, for releasing to close it. */
constexpr double kLoopCloseReachPx = 70.0;
constexpr const char* kCylinderPointsPref = "/topology/cylinderPoints";
constexpr const char* kHandleFalloffPref = "/topology/handleFalloff";

const glm::vec4 kKnotRim(0.08f, 0.08f, 0.08f, 1.0f);
const glm::vec4 kKnotFill(0.9f, 0.9f, 0.9f, 1.0f);
const glm::vec4 kStroke(0.85f, 0.85f, 0.85f, 1.0f);

std::vector<glm::dvec3> toVecs(const json& j)
{
    std::vector<glm::dvec3> out;
    if (j.is_array())
        for (const json& v : j)
            if (v.is_array() && v.size() == 3)
                out.emplace_back(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
    return out;
}

double distanceToPolyline(const glm::dvec3& p, const std::vector<glm::dvec3>& line)
{
    double best = std::numeric_limits<double>::max();
    for (size_t i = 0; i + 1 < line.size(); ++i)
    {
        glm::dvec3 ab = line[i + 1] - line[i];
        double t = std::clamp(glm::dot(p - line[i], ab) / std::max(glm::dot(ab, ab), 1e-300), 0.0, 1.0);
        best = std::min(best, glm::length(line[i] + ab * t - p));
    }
    if (line.size() == 1)
        best = glm::length(line[0] - p);
    return best;
}

/** Splits a closed loop at the corner indices into sides, each from one corner to the next inclusive. */
json loopSides(const std::vector<glm::dvec3>& loop, const std::vector<int>& corners, bool fixed)
{
    json sides = json::array();
    for (size_t i = 0; i < corners.size(); ++i)
    {
        std::vector<glm::dvec3> span = retopo::polylineSpan(loop, corners[i], corners[(i + 1) % corners.size()], true);
        sides.push_back({{"points", vecListJson(span)}, {"fixed", fixed}, {"count", fixed ? int(span.size()) - 1 : 0}});
    }
    return sides;
}

/** Which side of the plane most of the points lie on: 1, -1, or 0 when they all lie on it. */
double sideOf(const std::vector<glm::dvec3>& pts, const geo::SymmetryPlane& plane)
{
    double sum = 0.0, scale = 0.0;
    for (const glm::dvec3& p : pts)
    {
        sum += plane.distance(p);
        scale += std::abs(plane.distance(p));
    }
    return std::abs(sum) <= scale * 1e-6 ? 0.0 : (sum > 0.0 ? 1.0 : -1.0);
}

/**
 * Keeps a guide on the side of the plane most of it lies on: points past the plane move onto it, and a run of them
 * shrinks to its two ends, so the guide meets its mirror image down the middle instead of crossing it.
 */
std::vector<glm::dvec3> clipToSide(const std::vector<glm::dvec3>& pts, const geo::SymmetryPlane& plane)
{
    double ahead = 0.0, behind = 0.0;
    for (const glm::dvec3& p : pts)
        (plane.distance(p) > 0.0 ? ahead : behind) += std::abs(plane.distance(p));
    const double side = ahead >= behind ? 1.0 : -1.0;
    std::vector<glm::dvec3> out;
    std::vector<uint8_t> onPlane;
    for (const glm::dvec3& p : pts)
    {
        const bool past = plane.distance(p) * side < 0.0;
        if (past && onPlane.size() >= 2 && onPlane.back() && onPlane[onPlane.size() - 2])
        {
            out.pop_back();
            onPlane.pop_back();
        }
        out.push_back(past ? plane.project(p) : p);
        onPlane.push_back(past);
    }
    return out;
}
} // namespace

// Strokes

void TopologyTool::finishStroke(const ViewInfo& view, bool erase)
{
    LILA_ZONE();

    double travelled = 0.0;
    for (size_t i = 1; i < mStrokePx.size(); ++i)
        travelled += distPx(mStrokePx[i - 1], mStrokePx[i]);
    const bool click = mStroke.size() < 2 || travelled < 4.0;
    if (erase && mMode != TopoMode::Pencil)
        return;
    if (erase)
    {
        // Erase: drop every guide the stroke crosses.
        std::vector<retopo::Guide> kept;
        bool removed = false;
        for (const retopo::Guide& g : mGuides)
        {
            bool hit = false;
            for (const glm::dvec3& w : g.points)
                if (auto sp = view.project(w); sp && visible(w, view))
                    for (size_t i = 0; i + 1 < mStrokePx.size() && !hit; ++i)
                        hit = segmentDistPx(*sp, mStrokePx[i], mStrokePx[i + 1]) < 8.0;
            removed |= hit;
            if (!hit)
                kept.push_back(g);
        }
        if (removed)
        {
            mPickedGuide = -1;
            run("retopoSetGuides", targetCall({{"guides", guidesJson(kept)}}));
        }
        return;
    }
    if (click)
    {
        if (mMode == TopoMode::Pencil)
            mPickedGuide = pickGuide(mPressPx, view);
        else if (mMode == TopoMode::Patch)
        {
            if (Index e = pickBorderEdge(mPressPx, view); e != kInvalid)
                fillLoopAt(e, view);
        }
        else if (mMode == TopoMode::Handles && !mStroke.empty())
            beginHandles({mStroke.front()}, view);
        return;
    }
    // Loops close exactly where the preview drawn while dragging said they would: from the same screen points.
    std::vector<glm::dvec3> sketch = mStroke;
    bool forceClosed = false;
    if (mMode == TopoMode::Loops && !isHalfLoop(mStroke, view))
    {
        std::vector<std::optional<QPointF>> sp(mStrokePx.begin(), mStrokePx.end());
        if (const auto closure = loopClosure(sp))
        {
            sketch.clear();
            for (size_t i = 0; i < mStroke.size() && i < mStrokeHitPx.size(); ++i)
                if (mStrokeHitPx[i] >= closure->first && mStrokeHitPx[i] <= closure->second)
                    sketch.push_back(mStroke[i]);
            forceClosed = sketch.size() >= 3;
            if (!forceClosed)
                sketch = mStroke;
        }
    }
    const double upp = view.unitsPerPixel(sketch.front());
    retopo::StrokeOptions o;
    o.spacing = mMode == TopoMode::Pencil ? 4.0 * upp : std::max(3.0 * upp, edgeLengthNear(mStroke.front(), view) / 4.0);
    o.closeDistance = mMode == TopoMode::Stroke || mMode == TopoMode::Handles ? 0.0 : 15.0 * upp;
    o.cornerAngle = mMode == TopoMode::Pencil || mMode == TopoMode::Handles ? -1.0 : 55.0;
    retopo::SurfaceStroke s = retopo::processStroke(sketch, &mRefBvh, o);
    if (s.empty())
        return;
    if (forceClosed)
        s.closed = true;
    Index a = pickBorderPoint(mStrokePx.front(), view), b = pickBorderPoint(mStrokePx.back(), view);
    switch (mMode)
    {
    case TopoMode::Pencil: commitPencil(s, view); break;
    case TopoMode::Patch: commitPatch(s, a, b, view); break;
    case TopoMode::Strip: commitStrip(s, view); break;
    case TopoMode::Loops: commitLoops(s, view); break;
    case TopoMode::Stroke: commitStroke(s, a, b, view); break;
    case TopoMode::Handles: beginHandles(s.points, view); break;
    default: break;
    }
}

std::vector<glm::dvec3> TopologyTool::smoothOnSurface(std::vector<glm::dvec3> pts, bool closed, double amount) const
{
    const int passes = int(std::lround(amount * 20.0));
    const size_t n = pts.size();
    if (passes <= 0 || n < 3)
        return pts;
    for (int pass = 0; pass < passes; ++pass)
    {
        std::vector<glm::dvec3> next = pts;
        for (size_t i = closed ? 0 : 1; i < (closed ? n : n - 1); ++i)
            next[i] = onSurface(glm::mix(pts[i], (pts[(i + n - 1) % n] + pts[(i + 1) % n]) * 0.5, 0.5));
        pts = std::move(next);
    }
    return pts;
}

void TopologyTool::commitPencil(const retopo::SurfaceStroke& s, const ViewInfo& view)
{
    constexpr double kReachPx = 12.0;
    auto nearPx = [&](const glm::dvec3& w, QPointF px) {
        std::optional<QPointF> sp = visible(w, view) ? view.project(w) : std::nullopt;
        return sp && distPx(*sp, px) < kReachPx;
    };
    // A stroke starting or ending on an open guide's end carries that guide on, keeping its colour.
    std::vector<retopo::Guide> guides = mGuides;
    std::vector<glm::dvec3> stroke = smoothOnSurface(s.points, s.closed, pencilSmoothing());
    bool extended = false;
    retopo::Guide* touched = nullptr;
    auto mirror = [&](const glm::dvec3& w) { return mSymmetry ? mSymmetry->reflect(w) : w; };
    if (!s.closed && redrawGuide(guides, stroke, view))
    {
        extended = true;
        touched = &guides[mPickedGuide];
    }
    for (bool fromEnd : {false, true})
    {
        if (extended)
            break;
        QPointF touch = fromEnd ? mStrokePx.back() : mStrokePx.front();
        for (retopo::Guide& g : guides)
        {
            if (g.closed || g.points.size() < 2)
                continue;
            bool atFront = nearPx(g.points.front(), touch), atBack = !atFront && nearPx(g.points.back(), touch);
            // The mirror image's ends count too.
            bool mirrored = false;
            if (!atFront && !atBack && mSymmetry)
            {
                atFront = nearPx(mirror(g.points.front()), touch);
                atBack = !atFront && nearPx(mirror(g.points.back()), touch);
                mirrored = atFront || atBack;
            }
            if (!atFront && !atBack)
                continue;
            // A stroke drawn on the mirror's side continues the guide's mirror image, so it is reflected onto the guide's side.
            if (mSymmetry && sideOf(stroke, *mSymmetry) * sideOf(g.points, *mSymmetry) < 0.0)
                for (glm::dvec3& w : stroke)
                    w = mirror(w);
            if (fromEnd)
                std::reverse(stroke.begin(), stroke.end());
            if (atFront)
                std::reverse(g.points.begin(), g.points.end());
            g.points.insert(g.points.end(), stroke.begin() + 1, stroke.end());
            QPointF other = fromEnd ? mStrokePx.front() : mStrokePx.back();
            g.closed = !mirrored && g.points.size() > 3 && nearPx(g.points.front(), other);
            extended = true;
            touched = &g;
            break;
        }
        if (extended)
            break;
    }
    if (!extended)
    {
        guides.push_back({.points = stroke,
                          .color = retopo::guidePaletteColor(int(mGuides.size())),
                          .closed = s.closed,
                          .width = pencilWidth() * view.unitsPerPixel(stroke.front())});
        mPickedGuide = -1;
    }
    if (mSymmetry)
    {
        retopo::Guide& g = extended ? *touched : guides.back();
        if (!g.closed)
        {
            g.points = clipToSide(g.points, *mSymmetry);
            // Ends near the middle land on it, so the guide joins its mirror.
            for (glm::dvec3* end : {&g.points.front(), &g.points.back()})
            {
                auto a = view.project(*end), b = view.project(mSymmetry->project(*end));
                if (a && b && distPx(*a, *b) < kReachPx)
                    *end = mSymmetry->project(*end);
            }
        }
    }
    run("retopoSetGuides", targetCall({{"guides", guidesJson(guides)}}));
    refresh();
}

std::optional<TopologyTool::GuideTouch> TopologyTool::touchGuide(QPointF px, const ViewInfo& view, int only) const
{
    double best = 12.0;
    std::optional<GuideTouch> found;
    for (int gi = 0; gi < int(mGuides.size()); ++gi)
    {
        if (only >= 0 && gi != only)
            continue;
        const retopo::Guide& g = mGuides[gi];
        const size_t n = g.points.size();
        const size_t segs = n < 2 ? 0 : g.closed && n > 2 ? n : n - 1;
        for (bool mirrored : {false, true})
        {
            if (mirrored && !mSymmetry)
                break;
            for (size_t i = 0; i < segs; ++i)
            {
                glm::dvec3 wa = g.points[i], wb = g.points[(i + 1) % n];
                if (mirrored)
                {
                    wa = mSymmetry->reflect(wa);
                    wb = mSymmetry->reflect(wb);
                }
                if (!visible(wa, view) && !visible(wb, view))
                    continue;
                auto a = view.project(wa), b = view.project(wb);
                if (!a || !b)
                    continue;
                const QPointF ab = *b - *a;
                const double len2 = QPointF::dotProduct(ab, ab);
                const double t = len2 > 0.0 ? std::clamp(QPointF::dotProduct(px - *a, ab) / len2, 0.0, 1.0) : 0.0;
                if (double d = distPx(px, *a + ab * t); d < best)
                {
                    best = d;
                    found = GuideTouch{gi, double(i) + t, mirrored};
                }
            }
        }
    }
    return found;
}

bool TopologyTool::redrawGuide(std::vector<retopo::Guide>& guides, std::vector<glm::dvec3>& stroke, const ViewInfo& view) const
{
    if (mPickedGuide < 0 || mPickedGuide >= int(guides.size()) || stroke.size() < 2 || mStrokePx.size() < 2)
        return false;
    // A stroke that starts and ends at the same spot is a loop of its own, not a redraw.
    if (distPx(mStrokePx.front(), mStrokePx.back()) < 12.0)
        return false;
    std::optional<GuideTouch> a = touchGuide(mStrokePx.front(), view, mPickedGuide), b = touchGuide(mStrokePx.back(), view, mPickedGuide);
    if (!a && !b)
        return false;
    retopo::Guide& g = guides[mPickedGuide];
    std::vector<glm::dvec3>& pts = g.points;
    const size_t n = pts.size();
    if (mSymmetry && (a ? a->mirrored : b->mirrored))
        for (glm::dvec3& w : stroke)
            w = mSymmetry->reflect(w);
    const QPointF touchPx = a ? mStrokePx.front() : mStrokePx.back();
    if (!a)
    {
        std::reverse(stroke.begin(), stroke.end());
        a = b;
        b.reset();
    }

    if (!b)
    {
        // From the guide out into open space: the stroke replaces the guide from there on, toward where it heads.
        if (g.closed)
            return false;
        auto nearEnd = [&](const glm::dvec3& w) {
            auto sp = view.project(a->mirrored && mSymmetry ? mSymmetry->reflect(w) : w);
            return sp && distPx(*sp, touchPx) < 12.0;
        };
        // From an end it continues the guide instead, which the caller does.
        if (nearEnd(pts.front()) || nearEnd(pts.back()))
            return false;
        const size_t seg = std::min(size_t(a->at), n - 2);
        const glm::dvec3 tangent = pts[seg + 1] - pts[seg];
        const glm::dvec3 heading = stroke[std::min<size_t>(5, stroke.size() - 1)] - stroke.front();
        std::vector<glm::dvec3> out;
        if (glm::dot(heading, tangent) >= 0.0)
        {
            for (size_t i = 0; i < n && double(i) < a->at; ++i)
                out.push_back(pts[i]);
            out.insert(out.end(), stroke.begin(), stroke.end());
        }
        else
        {
            out.assign(stroke.rbegin(), stroke.rend());
            for (size_t i = 0; i < n; ++i)
                if (double(i) > a->at)
                    out.push_back(pts[i]);
        }
        pts = std::move(out);
        return pts.size() >= 2;
    }

    if (g.closed)
    {
        // The points strictly between two positions, walking forward round the loop.
        auto arc = [&](double from, double to) {
            std::vector<glm::dvec3> out;
            const double len = std::fmod(to - from + double(n), double(n));
            for (size_t k = 0; k <= n; ++k)
            {
                const double q = std::floor(from) + double(k), rel = q - from;
                if (rel <= 0.0)
                    continue;
                if (rel >= len)
                    break;
                out.push_back(pts[size_t(q) % n]);
            }
            return out;
        };
        auto at = [&](double q) {
            q = std::fmod(q + double(n), double(n));
            const size_t i = size_t(q) % n;
            return glm::mix(pts[i], pts[(i + 1) % n], q - std::floor(q));
        };
        // Of the two arcs between the stroke's ends, it replaces the one it was drawn along.
        const double forward = std::fmod(b->at - a->at + double(n), double(n));
        const glm::dvec3 mid = stroke[stroke.size() / 2];
        const bool replaceForward = glm::distance(at(a->at + forward * 0.5), mid) <= glm::distance(at(b->at + (double(n) - forward) * 0.5), mid);
        std::vector<glm::dvec3> out;
        if (replaceForward)
        {
            out = stroke;
            std::vector<glm::dvec3> keep = arc(b->at, a->at);
            out.insert(out.end(), keep.begin(), keep.end());
        }
        else
        {
            out.assign(stroke.rbegin(), stroke.rend());
            std::vector<glm::dvec3> keep = arc(a->at, b->at);
            out.insert(out.end(), keep.begin(), keep.end());
        }
        pts = std::move(out);
        return pts.size() >= 3;
    }

    if (a->at > b->at)
    {
        std::reverse(stroke.begin(), stroke.end());
        std::swap(a, b);
    }
    std::vector<glm::dvec3> out;
    for (size_t i = 0; i < n && double(i) < a->at; ++i)
        out.push_back(pts[i]);
    out.insert(out.end(), stroke.begin(), stroke.end());
    for (size_t i = 0; i < n; ++i)
        if (double(i) > b->at)
            out.push_back(pts[i]);
    pts = std::move(out);
    return true;
}

void TopologyTool::bendGuide(const glm::dvec3& to)
{
    if (mDragGuide < 0 || mDragGuide >= int(mGuides.size()) || mGuideReach.size() != mGuideStart.size())
        return;
    const glm::dvec3 delta = to - mGuideFrom;
    std::vector<glm::dvec3>& pts = mGuides[mDragGuide].points;
    pts.resize(mGuideStart.size());
    for (size_t i = 0; i < pts.size(); ++i)
    {
        const double r = std::min(mGuideReach[i], 1.0);
        const double w = (1.0 - r * r) * (1.0 - r * r);
        pts[i] = w > 0.0 ? onSurface(mGuideStart[i] + delta * w) : mGuideStart[i];
    }
}

void TopologyTool::commitPatch(const retopo::SurfaceStroke& s, Index a, Index b, const ViewInfo& view)
{
    const double edge = edgeLengthNear(s.points.front(), view);
    if (a != kInvalid && b != kInvalid && a != b)
    {
        BorderLoop loop = borderThrough(a);
        if (std::find(loop.points.begin(), loop.points.end(), b) != loop.points.end())
        {
            std::vector<glm::dvec3> arc = borderArc(loop, b, a);
            std::vector<glm::dvec3> path = s.points;
            path.front() = pointWorld(a);
            path.back() = pointWorld(b);
            std::vector<int> cuts;
            for (int c : s.corners)
                if (c > 0 && c + 1 < int(path.size()))
                    cuts.push_back(c);
            if (cuts.empty())
                cuts = {int(path.size() - 1) / 3, int(2 * (path.size() - 1)) / 3};
            if (cuts.size() > 4)
                cuts.resize(4);
            cuts.erase(std::remove_if(cuts.begin(), cuts.end(), [&](int c) { return c <= 0 || c >= int(path.size()) - 1; }), cuts.end());
            std::vector<int> breaks = {0};
            breaks.insert(breaks.end(), cuts.begin(), cuts.end());
            breaks.push_back(int(path.size()) - 1);
            breaks.erase(std::unique(breaks.begin(), breaks.end()), breaks.end());
            json sides = json::array();
            std::vector<double> lengths;
            for (size_t i = 0; i + 1 < breaks.size(); ++i)
            {
                std::vector<glm::dvec3> span = retopo::polylineSpan(path, breaks[i], breaks[i + 1], false);
                lengths.push_back(retopo::polylineLength(span));
                sides.push_back({{"points", vecListJson(span)}, {"fixed", false}, {"count", 0}});
            }
            sides.push_back({{"points", vecListJson(arc)}, {"fixed", true}, {"count", int(arc.size()) - 1}});
            // A U against the border becomes a clean grid: the far side matches the border, the legs match each other.
            if (sides.size() == 4)
            {
                sides[1]["count"] = int(arc.size()) - 1;
                int legs = std::max(1, int(std::lround((lengths[0] + lengths[2]) * 0.5 / edge)));
                sides[0]["count"] = legs;
                sides[2]["count"] = legs;
            }
            createConstruct(ConstructKind::Patch, {{"sides", sides}}, edge);
            return;
        }
    }
    if (!s.closed)
    {
        log::warn("Patch: close the shape, or start and end it on the retopo border");
        return;
    }
    size_t found = s.corners.size();
    int wanted = found >= 3 && found <= 6 ? int(found) : found > 6 ? 6 : 4;
    std::vector<int> corners = retopo::patchCorners(s.points, wanted);
    if (corners.size() < 2)
        return;
    createConstruct(ConstructKind::Patch, {{"sides", loopSides(s.points, corners, false)}}, edge);
}

void TopologyTool::fillLoopAt(Index edge, const ViewInfo&)
{
    if (!mRetopo)
        return;
    retopo::BorderRun run = retopo::walkBorder(*mRetopo, edge, 180.0);
    if (!run.closed)
    {
        log::warn("Cap: that border is open, it needs to run all the way round");
        return;
    }
    std::vector<glm::dvec3> loop;
    for (Index p : run.points)
        loop.push_back(pointWorld(p));
    if (loop.size() > 1 && loop.front() == loop.back())
        loop.pop_back();
    if (loop.size() % 2 != 0)
    {
        log::warn("Cap: the border has {} edges. Quads need an even count, so add or remove one point on it", loop.size());
        return;
    }
    // Four sides, opposite ones equal, so a round ring caps with an even grid rather than a sliver along one side.
    const int n = int(loop.size());
    const std::vector<int> found = retopo::patchCorners(loop, 4);
    const int c0 = found.empty() ? 0 : found.front();
    const int quarter = std::max(1, int(std::lround(n / 4.0)));
    std::vector<int> corners = {c0, (c0 + quarter) % n, (c0 + n / 2) % n, (c0 + n / 2 + quarter) % n};
    std::sort(corners.begin(), corners.end());
    json spec = {{"sides", loopSides(loop, corners, true)}};
    if (std::optional<glm::dvec3> out = capDirection(run.points))
        spec["lift"] = vecJson(*out);
    createConstruct(ConstructKind::Patch, spec, 0.0);
}

std::optional<glm::dvec3> TopologyTool::capDirection(const std::vector<Index>& loop) const
{
    // The loop's plane normal, turned away from the faces behind it: a tube's end points out of the tube.
    std::set<Index> on(loop.begin(), loop.end());
    glm::dvec3 centre(0.0), normal(0.0), behind(0.0);
    int behindCount = 0;
    for (size_t i = 0; i < loop.size(); ++i)
    {
        const glm::dvec3 a = pointWorld(loop[i]), b = pointWorld(loop[(i + 1) % loop.size()]);
        centre += a / double(loop.size());
        normal += glm::cross(a, b);
    }
    for (Index e = 0; e < mRetopo->edgeCapacity(); ++e)
        if (mRetopo->edgeValid(e))
        {
            const Index a = mRetopo->edgePoint(e, 0), b = mRetopo->edgePoint(e, 1);
            if (on.contains(a) != on.contains(b))
            {
                behind += pointWorld(on.contains(a) ? b : a);
                ++behindCount;
            }
        }
    if (glm::length(normal) < 1e-12 || behindCount == 0)
        return std::nullopt;
    normal = glm::normalize(normal);
    return glm::dot(normal, centre - behind / double(behindCount)) >= 0.0 ? normal : -normal;
}

void TopologyTool::pathKnots(const retopo::SurfaceStroke& s, double spacing, std::vector<glm::dvec3>& knots, std::vector<int>& corners) const
{
    const int n = int(s.points.size());
    std::vector<int> breaks;
    if (!s.closed)
        breaks.push_back(0);
    for (int c : s.corners)
        if (s.closed || (c > 0 && c < n - 1))
            breaks.push_back(c);
    if (!s.closed)
        breaks.push_back(n - 1);
    if (s.closed && breaks.empty())
        breaks.push_back(0);
    const size_t spans = s.closed ? breaks.size() : breaks.size() - 1;
    for (size_t i = 0; i < spans; ++i)
    {
        std::vector<glm::dvec3> span = retopo::polylineSpan(s.points, breaks[i], breaks[(i + 1) % breaks.size()], s.closed);
        // A closed line with one break is a single span all the way round, back to where it started.
        if (s.closed && breaks.size() == 1)
        {
            span.assign(s.points.begin() + breaks[0], s.points.end());
            span.insert(span.end(), s.points.begin(), s.points.begin() + breaks[0] + 1);
        }
        int segs = std::max(s.closed && breaks.size() == 1 ? 3 : 1, int(std::lround(retopo::polylineLength(span) / spacing)));
        std::vector<glm::dvec3> pts = retopo::resamplePolyline(span, segs, false, &mRefBvh);
        bool isCorner = std::find(s.corners.begin(), s.corners.end(), breaks[i]) != s.corners.end();
        for (size_t k = 0; k + 1 < pts.size(); ++k)
        {
            knots.push_back(pts[k]);
            corners.push_back(k == 0 && isCorner ? 1 : 0);
        }
    }
    if (!s.closed)
    {
        knots.push_back(s.points.back());
        corners.push_back(0);
    }
}

void TopologyTool::commitStrip(const retopo::SurfaceStroke& s, const ViewInfo& view)
{
    const double width = 2.0 * brushWorld(s.points.front(), view);
    std::vector<glm::dvec3> knots;
    std::vector<int> corners;
    pathKnots(s, 2.0 * width, knots, corners);
    if (knots.size() < 2)
        return;
    json spec = {{"knots", vecListJson(knots)}, {"corners", corners}, {"width", width}, {"closed", s.closed},
                 {"rows", std::max(1, PrefStore::get().value<int>("general", kStripRowsPref, 1))}};
    auto edgeRow = [&](QPointF px, size_t knot) {
        Index e = pickBorderEdge(px, view);
        if (e == kInvalid)
            return json();
        glm::dvec3 p0 = pointWorld(mRetopo->edgePoint(e, 0)), p1 = pointWorld(mRetopo->edgePoint(e, 1));
        knots[knot] = (p0 + p1) * 0.5;
        return json::array({vecJson(p0), vecJson(p1)});
    };
    if (!s.closed)
    {
        if (json row = edgeRow(mStrokePx.front(), 0); !row.is_null())
            spec["startRow"] = row;
        if (json row = edgeRow(mStrokePx.back(), knots.size() - 1); !row.is_null())
            spec["endRow"] = row;
        spec["knots"] = vecListJson(knots);
    }
    createConstruct(ConstructKind::Strip, spec, width);
}

bool TopologyTool::isHalfLoop(const std::vector<glm::dvec3>& pts, const ViewInfo& view) const
{
    if (!mSymmetry || pts.size() < 3)
        return false;
    // Both ends on the middle and the rest on one side: half of a loop the mirror completes.
    auto onMiddle = [&](const glm::dvec3& w) {
        auto a = view.project(w), b = view.project(mSymmetry->project(w));
        return a && b && distPx(*a, *b) < kLoopCloseReachPx * 0.6;
    };
    double sum = 0.0, scale = 0.0;
    for (const glm::dvec3& p : pts)
    {
        sum += mSymmetry->distance(p);
        scale += std::abs(mSymmetry->distance(p));
    }
    return onMiddle(pts.front()) && onMiddle(pts.back()) && scale > 0.0 && std::abs(sum) >= 0.8 * scale;
}

void TopologyTool::drawLoopPreview(OverlayPainter& p, const ViewInfo& view) const
{
    if (mStrokePx.size() < 2)
        return;
    const bool mono = viewportDisplay::monotone();
    const glm::vec4 good = mono ? glm::vec4(1.0f) : glm::vec4(0.35f, 0.95f, 0.45f, 1.0f);
    const glm::vec4 open = mono ? glm::vec4(0.6f, 0.6f, 0.6f, 1.0f) : glm::vec4(1.0f, 0.4f, 0.3f, 1.0f);
    const QPointF start = mStrokePx.front(), end = mStrokePx.back();
    const QPointF tag = mCursor + QPointF(16.0, 18.0);
    if (isHalfLoop(mStroke, view))
    {
        // The mirror image the release adds, dashed.
        std::vector<QPointF> mirrored;
        for (const glm::dvec3& w : mStroke)
            if (auto sp = view.project(mSymmetry->reflect(w)))
                mirrored.push_back(*sp);
        p.dashedPolyline(mirrored, 2.0f, 6.0f, good);
        p.label(tag, "Release: half loop, mirrored", good);
        return;
    }
    std::vector<std::optional<QPointF>> sp(mStrokePx.begin(), mStrokePx.end());
    const double reach = kLoopCloseReachPx + pencilLazyRadius();
    if (const auto closure = loopClosure(sp))
    {
        p.line(mStrokePx[closure->second], mStrokePx[closure->first], 2.5f, good);
        p.disc(mStrokePx[closure->first], 5.0f, good, 16);
        p.label(tag, "Release: closes", good);
        return;
    }
    // The ring the end has to come back into, round the start.
    std::vector<QPointF> ring;
    for (int k = 0; k < 48; ++k)
    {
        const double a = k / 48.0 * 6.283185307179586;
        ring.push_back(start + QPointF(std::cos(a), std::sin(a)) * reach);
    }
    p.polyline(ring, 1.5f, open, true);
    p.disc(start, 4.0f, open, 16);
    p.dashedLine(end, start, 1.5f, 6.0f, open);
    p.label(tag, "Release: nothing, bring the end back to the start", open);
}

retopo::SurfaceStroke TopologyTool::mirrorHalfLoop(const retopo::SurfaceStroke& s, const ViewInfo& view) const
{
    if (!isHalfLoop(s.points, view))
        return {};
    std::vector<glm::dvec3> half = s.points;
    half.front() = mSymmetry->project(half.front());
    half.back() = mSymmetry->project(half.back());
    const int m = int(half.size());
    retopo::SurfaceStroke full;
    full.closed = true;
    full.points = half;
    for (int i = m - 2; i >= 1; --i)
        full.points.push_back(mSymmetry->reflect(half[i]));
    // The ends become knots: as corners here, so pathKnots breaks there, and as anchors in the spec.
    full.corners = {0};
    for (int c : s.corners)
        if (c > 0 && c < m - 1)
            full.corners.push_back(c);
    full.corners.push_back(m - 1);
    for (int i = m - 2; i >= 1; --i)
        if (std::find(s.corners.begin(), s.corners.end(), i) != s.corners.end())
            full.corners.push_back(m + (m - 2 - i));
    return full;
}

std::optional<std::pair<size_t, size_t>> TopologyTool::loopClosure(const std::vector<std::optional<QPointF>>& sp) const
{
    // A hand-drawn loop ends short of its start or runs on past it: the closest pass between its first and last thirds
    // closes it, and anything beyond that is trimmed.
    const size_t n = sp.size();
    if (n < 8)
        return std::nullopt;
    const size_t third = std::max<size_t>(2, n / 3);
    std::vector<double> along(n, 0.0);
    for (size_t i = 1; i < n; ++i)
        along[i] = along[i - 1] + (sp[i] && sp[i - 1] ? distPx(*sp[i], *sp[i - 1]) : 0.0);
    double best = kLoopCloseReachPx + pencilLazyRadius();
    std::optional<std::pair<size_t, size_t>> found;
    for (size_t i = 0; i < third; ++i)
        for (size_t j = n - third; j < n; ++j)
            if (sp[i] && sp[j] && j > i + 3)
                // The way round has to be well longer than the gap, so a line that merely ends near its start stays open.
                if (double d = distPx(*sp[i], *sp[j]); d < best && along[j] - along[i] > 2.5 * d + 20.0)
                {
                    best = d;
                    found = std::pair{i, j};
                }
    return found;
}

retopo::SurfaceStroke TopologyTool::closeLoopStroke(const retopo::SurfaceStroke& s, const ViewInfo& view) const
{
    if (s.closed)
        return s;
    std::vector<std::optional<QPointF>> sp(s.points.size());
    for (size_t i = 0; i < sp.size(); ++i)
        sp[i] = view.project(s.points[i]);
    const std::optional<std::pair<size_t, size_t>> closure = loopClosure(sp);
    if (!closure)
        return s;
    const auto [from, to] = *closure;
    retopo::SurfaceStroke out;
    out.closed = true;
    out.points.assign(s.points.begin() + std::ptrdiff_t(from), s.points.begin() + std::ptrdiff_t(to) + 1);
    for (int c : s.corners)
        if (c > int(from) && c < int(to))
            out.corners.push_back(c - int(from));
    return out;
}

void TopologyTool::commitLoops(const retopo::SurfaceStroke& drawn, const ViewInfo& view)
{
    retopo::SurfaceStroke s = mirrorHalfLoop(drawn, view);
    const bool mirrored = !s.empty();
    if (!mirrored)
        s = closeLoopStroke(drawn, view);
    if (!s.closed)
    {
        if (mSymmetry)
            log::warn("Loops: draw a closed line round the opening, or half of one from the middle back to the middle");
        else
            log::warn("Loops: draw a closed line round the opening, ending where it started");
        return;
    }
    const double spacing = edgeLengthNear(s.points.front(), view);
    std::vector<glm::dvec3> knots;
    std::vector<int> corners;
    // Knots a few rings apart: enough to reshape the line without a handle on every point.
    pathKnots(s, 3.0 * spacing, knots, corners);
    if (knots.size() < 3)
        return;
    json anchors = json::array();
    if (mirrored)
        for (const glm::dvec3& end : {s.points.front(), s.points[drawn.points.size() - 1]})
        {
            size_t best = 0;
            for (size_t k = 1; k < knots.size(); ++k)
                if (glm::distance(knots[k], end) < glm::distance(knots[best], end))
                    best = k;
            corners[best] = 0;
            anchors.push_back(int(best));
        }
    json spec = {{"knots", vecListJson(knots)},
                 {"corners", corners},
                 {"anchors", anchors},
                 {"spacing", spacing},
                 {"rings", std::max(0, PrefStore::get().value<int>("general", kLoopsRingsPref, 3))},
                 {"width", std::max(1, PrefStore::get().value<int>("general", kLoopsRingsPref, 3)) * spacing},
                 {"inner", std::max(0, PrefStore::get().value<int>("general", kLoopsInnerPref, 0))}};
    createConstruct(ConstructKind::Loops, spec, spacing);
}

json TopologyTool::strokeBandSides(std::vector<glm::dvec3> path, Index a, Index b) const
{
    constexpr int kMaxLeg = 4;
    const BorderLoop loop = borderThrough(a);
    const auto it = std::find(loop.points.begin(), loop.points.end(), a);
    if (it == loop.points.end() || path.size() < 2)
        return nullptr;
    path.front() = pointWorld(a);
    if (b != kInvalid)
        path.back() = pointWorld(b);
    const double length = retopo::polylineLength(path);
    if (length < 1e-12)
        return nullptr;
    auto unit = [](const glm::dvec3& v) { return glm::length(v) > 1e-12 ? glm::normalize(v) : glm::dvec3(0.0); };
    // How far along the path its closest point to w is, how far away that is, and which way the path runs there.
    struct Beside
    {
        double fraction = 0.0, distance = std::numeric_limits<double>::max();
        glm::dvec3 tangent{0.0};
    };
    auto beside = [&](const glm::dvec3& w) {
        Beside out;
        double run = 0.0;
        for (size_t i = 0; i + 1 < path.size(); ++i)
        {
            const glm::dvec3 d = path[i + 1] - path[i];
            const double len = glm::length(d);
            if (len < 1e-12)
                continue;
            const double t = std::clamp(glm::dot(w - path[i], d) / (len * len), 0.0, 1.0);
            if (const double away = glm::length(w - (path[i] + d * t)); away < out.distance)
                out = {(run + len * t) / length, away, d / len};
            run += len;
        }
        return out;
    };
    const glm::dvec3 start = unit(retopo::pointAlong(path, 0.1) - path.front());
    const int n = int(loop.points.size()), anchor = int(it - loop.points.begin());
    json best = nullptr;
    double bestAway = std::numeric_limits<double>::max();
    for (int step : {1, -1})
    {
        std::vector<Index> ids;
        std::vector<glm::dvec3> walk;
        for (int k = 0; k < n; ++k)
        {
            const int i = anchor + step * k;
            if (!loop.closed && (i < 0 || i >= n))
                break;
            ids.push_back(loop.points[((i % n) + n) % n]);
            walk.push_back(loop.world[((i % n) + n) % n]);
        }
        const int count = int(walk.size());
        auto dir = [&](int i) { return unit(walk[i + 1] - walk[i]); };
        int leg = 0;
        while (leg < kMaxLeg && leg + 1 < count && std::abs(glm::dot(dir(leg), start)) < 0.7)
            ++leg;
        // Only a real corner turns the border alongside the stroke; a curve that comes round to it is a border to sweep.
        if (leg == 0 || leg + 1 >= count || glm::dot(dir(leg), start) < 0.7 || glm::dot(dir(leg - 1), dir(leg)) > 0.77)
            continue;
        double legLength = 0.0;
        for (int i = 0; i < leg; ++i)
            legLength += glm::length(walk[i + 1] - walk[i]);
        const int ahead = b == kInvalid ? -1 : int(std::find(ids.begin(), ids.end(), b) - ids.begin());
        const bool returns = ahead > leg && ahead < count;
        int end = leg;
        while (end + 1 < count && ids[end] != b)
        {
            const Beside next = beside(walk[end + 1]);
            if (glm::dot(dir(end), next.tangent) < 0.5 || next.distance > legLength * 3.0 || (!returns && beside(walk[end]).fraction > 0.999))
                break;
            ++end;
        }
        if (end == leg)
            continue;
        const bool closes = returns && ahead >= end && ahead - end <= kMaxLeg;
        if (!closes)
        {
            int nearest = leg + 1;
            for (int i = leg + 1; i <= end; ++i)
                if (glm::length(walk[i] - path.back()) < glm::length(walk[nearest] - path.back()))
                    nearest = i;
            end = nearest;
        }
        double away = 0.0;
        for (int i = leg; i <= end; ++i)
            away += beside(walk[i]).distance / (end - leg + 1);
        if (away >= bestAway)
            continue;

        const int along = end - leg, farLeg = closes ? ahead - end : leg;
        const std::vector<glm::dvec3> base(walk.begin() + leg, walk.begin() + end + 1);
        // Spaced along the stroke as the border's points are along the border, so the edges between them stay straight.
        std::vector<double> at{0.0};
        for (int i = 1; i <= along; ++i)
            at.push_back(at.back() + glm::length(base[i] - base[i - 1]));
        const int edges = along + (leg + farLeg) % 2;
        std::vector<glm::dvec3> far{path.front()};
        for (int k = 1; k < edges; ++k)
        {
            const double u = double(k) * along / edges;
            const int i = std::min(int(u), along - 1);
            far.push_back(onSurface(retopo::pointAlong(path, glm::mix(at[i], at[i + 1], u - i) / at.back())));
        }
        far.push_back(path.back());
        std::vector<glm::dvec3> closing;
        for (int k = 0; k <= farLeg; ++k)
            closing.push_back(closes                  ? walk[ahead - k]
                              : k == 0 || k == farLeg ? (k == 0 ? path.back() : walk[end])
                                                      : onSurface(glm::mix(path.back(), walk[end], double(k) / farLeg)));
        json sides = json::array();
        auto side = [&](const std::vector<glm::dvec3>& pts) {
            if (pts.size() >= 2)
                sides.push_back({{"points", vecListJson(pts)}, {"fixed", true}, {"count", int(pts.size()) - 1}});
        };
        side(far);
        side(closing);
        side({base.rbegin(), base.rend()});
        side({walk.rend() - leg - 1, walk.rend()});
        best = std::move(sides);
        bestAway = away;
    }
    return best;
}

void TopologyTool::commitStroke(const retopo::SurfaceStroke& s, Index a, Index b, const ViewInfo& view)
{
    const double edge = edgeLengthNear(s.points.front(), view);
    const bool turns = std::ranges::any_of(s.corners, [&](int c) { return c > 0 && c + 1 < int(s.points.size()); });
    if (!turns && a != b)
    {
        json sides = a != kInvalid ? strokeBandSides(s.points, a, b) : json();
        if (sides.is_null() && b != kInvalid)
            sides = strokeBandSides({s.points.rbegin(), s.points.rend()}, b, a);
        if (!sides.is_null())
        {
            createConstruct(ConstructKind::Patch, {{"sides", sides}}, edge);
            return;
        }
    }
    if (a != kInvalid && b != kInvalid && a != b)
    {
        BorderLoop loop = borderThrough(a);
        if (std::find(loop.points.begin(), loop.points.end(), b) != loop.points.end())
        {
            commitPatch(s, a, b, view);
            return;
        }
    }
    std::vector<glm::dvec3> path = s.points;
    if (a == kInvalid && b != kInvalid)
    {
        std::reverse(path.begin(), path.end());
        std::swap(a, b);
    }
    if (a != kInvalid)
    {
        BorderLoop loop = borderThrough(a);
        auto it = std::find(loop.points.begin(), loop.points.end(), a);
        if (it == loop.points.end() || loop.world.size() < 2)
            return;
        int anchor = int(it - loop.points.begin());
        const int n = int(loop.world.size());
        path.front() = loop.world[anchor];
        int sign = 1;
        if (!loop.closed && anchor == n - 1)
            sign = -1;
        else if (loop.closed || anchor > 0)
        {
            // The border edge the stroke leaves most squarely is the one carried; on a straight border, the stroke's right.
            glm::dvec3 d = glm::normalize(path[std::min<size_t>(3, path.size() - 1)] - path.front());
            glm::dvec3 forward = glm::normalize(loop.world[(anchor + 1) % n] - loop.world[anchor]);
            glm::dvec3 backward = glm::normalize(loop.world[(anchor + n - 1) % n] - loop.world[anchor]);
            double squareF = std::abs(glm::dot(forward, d)), squareB = std::abs(glm::dot(backward, d));
            if (std::abs(squareF - squareB) > 0.3)
                sign = squareF < squareB ? 1 : -1;
            else
                sign = glm::dot(glm::cross(normalAt(path.front()), d), forward) > 0.0 ? 1 : -1;
        }
        // Two edges wide, or one where the border turns a corner after the first.
        const int second = loop.closed ? (anchor + 2 * sign + 2 * n) % n : anchor + 2 * sign;
        const int first = loop.closed ? (anchor + sign + n) % n : anchor + sign;
        const glm::dvec3 one = loop.world[first] - loop.world[anchor];
        const glm::dvec3 two = second >= 0 && second < n ? loop.world[second] - loop.world[first] : one;
        const int span = glm::dot(one, two) > 0.77 * glm::length(one) * glm::length(two) ? 2 : 1;
        json spec = {{"border", vecListJson(loop.world)}, {"borderClosed", loop.closed}, {"anchor", anchor}, {"span", span * sign}, {"path", vecListJson(path)}};
        createConstruct(ConstructKind::Sweep, spec, edge);
        return;
    }

    // Drawn along a border: bridge the stroke to the stretch of border beside it.
    if (mRetopo)
    {
        auto screen = projectPoints(view);
        int near = 0;
        for (QPointF px : mStrokePx)
        {
            double best = std::numeric_limits<double>::max();
            for (Index e = 0; e < mRetopo->edgeCapacity(); ++e)
                if (mRetopo->edgeValid(e) && mRetopo->isBoundaryEdge(e))
                {
                    auto pa = screen[mRetopo->edgePoint(e, 0)], pb = screen[mRetopo->edgePoint(e, 1)];
                    if (pa && pb)
                        best = std::min(best, segmentDistPx(px, *pa, *pb));
                }
            near += best < brushRadius();
        }
        if (!mStrokePx.empty() && near >= int(mStrokePx.size() * 8 / 10))
        {
            auto nearestBorder = [&](const glm::dvec3& w) {
                Index best = kInvalid;
                double d = std::numeric_limits<double>::max();
                for (Index p = 0; p < mRetopo->pointCapacity(); ++p)
                    if (mRetopo->pointValid(p) && mRetopo->isBoundaryPoint(p))
                        if (double l = glm::length(pointWorld(p) - w); l < d)
                        {
                            d = l;
                            best = p;
                        }
                return best;
            };
            Index pa = nearestBorder(path.front()), pb = nearestBorder(path.back());
            BorderLoop loop = borderThrough(pa);
            std::vector<glm::dvec3> arc = borderArc(loop, pa, pb);
            if (arc.size() >= 2)
            {
                createConstruct(ConstructKind::Bridge, {{"a", vecListJson(arc)}, {"aFixed", true}, {"b", vecListJson(path)}}, edge);
                return;
            }
        }
    }

    // A second free stroke bridges to the last one still waiting.
    const retopo::ConstructRecord* pending = nullptr;
    for (const retopo::ConstructRecord& r : mRecords)
        if (r.kind == ConstructKind::Stroke && r.live)
            pending = &r;
    if (pending)
    {
        json other = pending->spec;
        int pendingId = pending->id;
        UndoChunk chunk("Bridge Strokes");
        run("retopoConstructDelete", {{"mesh", mRetopoName}, {"ids", {pendingId}}});
        refresh();
        createConstruct(ConstructKind::Bridge, {{"a", other["path"]}, {"b", vecListJson(path)}, {"divisions", other.value("divisions", 0)}}, edge);
        return;
    }
    int divisions = std::max(1, int(std::lround(s.length() / std::max(edge, 1e-9))));
    createConstruct(ConstructKind::Stroke, {{"path", vecListJson(path)}, {"divisions", divisions}}, edge);
}

// Cylinder

void TopologyTool::commitCylinderLine(QPointF from, QPointF to, const ViewInfo& view)
{
    if (distPx(from, to) < 5.0)
        return;
    QPointF mid = (from + to) * 0.5;
    glm::dvec3 hit;
    bool found = surfaceHit(mid, view, hit);
    for (int k = 1; !found && k < 16; ++k)
        for (int sign : {-1, 1})
            if (!found)
                found = surfaceHit(mid + (to - from) * (sign * k / 34.0), view, hit);
    if (!found)
    {
        log::warn("Cylinder: draw the line across the reference");
        return;
    }
    double depth = glm::length(hit - view.eye);
    glm::dvec3 o0, d0, o1, d1;
    view.ray(from, o0, d0);
    view.ray(to, o1, d1);
    glm::dvec3 across = (o1 + d1 * depth) - (o0 + d0 * depth);
    glm::dvec3 normal = glm::cross(across, view.viewDir(hit));
    if (glm::length(normal) < 1e-12)
        return;
    normal = glm::normalize(normal);
    json ring = {{"origin", vecJson(hit)}, {"normal", vecJson(normal)}, {"pick", vecJson(hit)}};

    auto insertInto = [&](int id) {
        return editConstruct(id, [&](json& spec) {
            json& rings = spec["rings"];
            std::vector<glm::dvec3> origins;
            for (const json& r : rings)
                origins.push_back(toVecs(json::array({r["origin"]}))[0]);
            if (origins.empty())
            {
                rings.push_back(ring);
                return;
            }
            size_t at = rings.size();
            double best = std::numeric_limits<double>::max();
            for (size_t i = 0; i + 1 < origins.size(); ++i)
            {
                glm::dvec3 ab = origins[i + 1] - origins[i];
                double t = glm::dot(hit - origins[i], ab) / std::max(glm::dot(ab, ab), 1e-300);
                if (t > 0.0 && t < 1.0)
                    if (double d = glm::length(origins[i] + ab * t - hit); d < best)
                    {
                        best = d;
                        at = i + 1;
                    }
            }
            if (at == rings.size() && glm::length(hit - origins.front()) < glm::length(hit - origins.back()))
                at = 0;
            rings.insert(rings.begin() + std::ptrdiff_t(at), ring);
        });
    };
    Hit h = pick(mid, view);
    if (const retopo::ConstructRecord* rec = record(h.construct); rec && rec->live && rec->kind == ConstructKind::Cylinder)
    {
        if (insertInto(h.construct))
            mCylinder = h.construct;
        return;
    }
    if (const retopo::ConstructRecord* rec = record(mCylinder); rec && rec->live)
    {
        insertInto(mCylinder);
        return;
    }
    int points = std::max(3, PrefStore::get().value<int>("general", kCylinderPointsPref, 8));
    mCylinder = createConstruct(ConstructKind::Cylinder, {{"rings", json::array({ring})}, {"points", points}}, 0.0);
}

// Auto region

void TopologyTool::paintRegion(QPointF px, const ViewInfo& view, bool on)
{
    glm::dvec3 hit;
    if (!surfaceHit(px, view, hit))
        return;
    if (mRegion.size() != mRefWorldMesh.faceCapacity())
        mRegion.assign(mRefWorldMesh.faceCapacity(), 0);
    double r = brushWorld(hit, view);
    geo::Bounds box;
    box.min = hit - glm::dvec3(r);
    box.max = hit + glm::dvec3(r);
    const geo::Triangulation& tris = mRefBvh.triangles();
    for (Index t : mRefBvh.overlapping(box))
    {
        Index f = tris.faces[t];
        if (f < mRegion.size() && glm::length(mRefWorldMesh.faceCentroid(f) - hit) <= r)
            mRegion[f] = on;
    }
}

void TopologyTool::floodRegionFrom(QPointF px, const ViewInfo& view)
{
    glm::dvec3 o, d;
    view.ray(px, o, d);
    geo::BvhHit hit;
    if (mRefBvh.empty() || !mRefBvh.raycast(o, d, hit) || !mRetopo)
        return;
    const geo::Mesh& ref = mRefWorldMesh;
    std::vector<uint8_t> barrier(ref.faceCapacity(), 0);
    const double step = view.unitsPerPixel(hit.point) * 2.0;
    for (Index e = 0; e < mRetopo->edgeCapacity(); ++e)
    {
        if (!mRetopo->edgeValid(e) || !mRetopo->isBoundaryEdge(e))
            continue;
        glm::dvec3 a = pointWorld(mRetopo->edgePoint(e, 0)), b = pointWorld(mRetopo->edgePoint(e, 1));
        int samples = std::max(2, int(glm::length(b - a) / std::max(step, 1e-9)));
        for (int k = 0; k <= samples; ++k)
            if (geo::BvhClosest c; mRefBvh.closestPoint(glm::mix(a, b, double(k) / samples), c) && c.face < barrier.size())
                barrier[c.face] = 1;
    }
    std::vector<uint8_t> in(ref.faceCapacity(), 0);
    std::vector<Index> stack{hit.face};
    size_t count = 0;
    while (!stack.empty())
    {
        Index f = stack.back();
        stack.pop_back();
        if (f >= in.size() || in[f] || !ref.faceValid(f))
            continue;
        in[f] = 1;
        ++count;
        if (barrier[f])
            continue;
        ref.forEachFaceCorner(f, [&](Index c) {
            Index g = ref.oppositeFace(ref.cornerEdge(c), f);
            if (g != kInvalid && !in[g])
                stack.push_back(g);
        });
    }
    if (count > ref.numFaces() * 6 / 10)
    {
        log::warn("Auto Region: the hole isn't closed off by retopo faces, so the fill ran over most of the reference");
        return;
    }
    if (mRegion.size() != in.size())
        mRegion.assign(in.size(), 0);
    for (size_t f = 0; f < in.size(); ++f)
        mRegion[f] |= in[f];
}

size_t TopologyTool::regionFaceCount() const { return size_t(std::count(mRegion.begin(), mRegion.end(), uint8_t(1))); }

void TopologyTool::clearRegion()
{
    std::fill(mRegion.begin(), mRegion.end(), uint8_t(0));
    viewportTools::requestRedraw();
}

bool TopologyTool::runRegion()
{
    refresh();
    std::vector<Index> faces;
    for (Index f = 0; f < mRegion.size(); ++f)
        if (mRegion[f])
            faces.push_back(f);
    if (faces.empty())
    {
        log::warn("Auto Region: paint the area to retopologise first");
        return false;
    }
    double edge = edgeLength();
    if (edge <= 0.0 && mRetopo && mRetopo->numEdges() > 0)
    {
        double sum = 0.0;
        int n = 0;
        for (Index e = 0; e < mRetopo->edgeCapacity(); ++e)
            if (mRetopo->edgeValid(e))
            {
                sum += glm::length(pointWorld(mRetopo->edgePoint(e, 0)) - pointWorld(mRetopo->edgePoint(e, 1)));
                ++n;
            }
        edge = n ? sum / n : 0.0;
    }
    if (edge <= 0.0)
    {
        geo::Bounds b = mRefWorldMesh.bounds();
        edge = glm::length(b.max - b.min) / 40.0;
    }
    json guides = json::array();
    for (const retopo::Guide& g : mGuides)
    {
        guides.push_back(vecListJson(g.points));
        if (mSymmetry)
        {
            std::vector<glm::dvec3> mirrored;
            for (const glm::dvec3& w : g.points)
                mirrored.push_back(mSymmetry->reflect(w));
            guides.push_back(vecListJson(mirrored));
        }
    }
    // The runs of retopo border along the region's edge are what the region stitches to.
    json borders = json::array();
    if (mRetopo)
    {
        std::vector<uint8_t> seen(mRetopo->pointCapacity(), 0);
        for (Index p = 0; p < mRetopo->pointCapacity(); ++p)
        {
            if (!mRetopo->pointValid(p) || !mRetopo->isBoundaryPoint(p) || seen[p])
                continue;
            BorderLoop loop = borderThrough(p);
            std::vector<uint8_t> near(loop.points.size(), 0);
            for (size_t i = 0; i < loop.points.size(); ++i)
            {
                seen[loop.points[i]] = 1;
                geo::BvhClosest c;
                if (mRefBvh.closestPoint(loop.world[i], c) && c.face < mRegion.size())
                {
                    bool marked = mRegion[c.face];
                    if (!marked)
                        mRefWorldMesh.forEachFaceCorner(c.face, [&](Index corner) {
                            Index g = mRefWorldMesh.oppositeFace(mRefWorldMesh.cornerEdge(corner), c.face);
                            marked |= g != kInvalid && g < mRegion.size() && mRegion[g];
                        });
                    near[i] = marked;
                }
            }
            retopo::RegionBorder whole;
            whole.points = loop.world;
            whole.closed = loop.closed;
            for (const retopo::RegionBorder& run : retopo::borderRuns(whole, near))
                if (run.points.size() >= (run.closed ? 3u : 2u))
                    borders.push_back({{"points", vecListJson(run.points)}, {"closed", run.closed}});
        }
    }
    json spec = {{"faces", faces}, {"referenceFaces", mRefWorldMesh.numFaces()}, {"edgeLength", edge}, {"guides", guides}, {"borders", borders}};
    if (!createConstruct(ConstructKind::Region, spec, edge))
        return false;
    clearRegion();
    return true;
}

// Handles

void TopologyTool::beginHandles(const std::vector<glm::dvec3>& path, const ViewInfo& view)
{
    if (!mRetopo || path.empty())
        return;
    geo::Mesh world = *mRetopo;
    for (Index p = 0; p < world.pointCapacity(); ++p)
        if (world.pointValid(p))
            world.setPosition(p, pointWorld(p));
    double radius = brushWorld(path.front(), view);
    std::vector<Index> region = retopo::regionAlong(world, path, radius);
    if (region.empty())
    {
        log::warn("Handles: drag across retopo faces to choose what they move");
        return;
    }
    std::vector<glm::dvec3> handles = path;
    if (path.size() > 1)
    {
        int count = std::clamp(int(std::lround(retopo::polylineLength(path) / (2.0 * radius))) + 1, 2, 8);
        handles = retopo::resamplePolyline(path, count - 1, false, &mRefBvh);
    }
    double falloff = std::clamp(PrefStore::get().value<double>("general", kHandleFalloffPref, 0.5), 0.0, 1.0);
    mRig = retopo::HandleRig(world, region, handles, falloff);
    mXforms.clear();
    for (const glm::dvec3& h : handles)
        mXforms.push_back({.pivot = h, .axis = normalAt(h)});
    mRigMesh = mRetopo;
    mRigFresh = true;
}

void TopologyTool::previewHandles()
{
    mMoved.clear();
    std::vector<glm::dvec3> pos = mRig.deform(mXforms);
    const std::vector<Index>& pts = mRig.points();
    for (size_t i = 0; i < pts.size(); ++i)
        mMoved[pts[i]] = onSurface(pos[i]);
}

void TopologyTool::commitHandles()
{
    mRigMesh = nullptr;
    mRigFresh = false;
    if (!mMoved.empty())
    {
        json points = json::array(), positions = json::array();
        for (auto& [p, pos] : mMoved)
        {
            points.push_back(p);
            positions.push_back(vecJson(pos));
        }
        run("retopoDrawMove", {{"mesh", mRetopoName}, {"points", points}, {"positions", positions}});
    }
    mMoved.clear();
    refresh();
    if (!mRetopo || mXforms.empty())
        return;
    // The rig starts again from where things now are, so the next drag builds on this one.
    std::vector<glm::dvec3> handles;
    for (const retopo::HandleXform& x : mXforms)
        handles.push_back(x.pivot + x.translate);
    geo::Mesh world = *mRetopo;
    for (Index p = 0; p < world.pointCapacity(); ++p)
        if (world.pointValid(p))
            world.setPosition(p, pointWorld(p));
    std::vector<Index> region = mRig.points();
    double falloff = std::clamp(PrefStore::get().value<double>("general", kHandleFalloffPref, 0.5), 0.0, 1.0);
    mRig = retopo::HandleRig(world, region, handles, falloff);
    std::vector<retopo::HandleXform> next;
    for (size_t i = 0; i < handles.size(); ++i)
        next.push_back({.pivot = handles[i], .axis = normalAt(handles[i]), .scale = 1.0});
    mXforms = std::move(next);
    mRigMesh = mRetopo;
}

void TopologyTool::clearHandles()
{
    mRig = retopo::HandleRig();
    mXforms.clear();
    mMoved.clear();
    mDragHandle = -1;
    mRigMesh = nullptr;
    mRigFresh = false;
    viewportTools::requestRedraw();
}

// Picking constructs' own controls

int TopologyTool::pickKnot(QPointF px, const ViewInfo& view, int* construct, double reachPx) const
{
    const ConstructKind kind = mMode == TopoMode::Strip ? ConstructKind::Strip : ConstructKind::Loops;
    if (mMode != TopoMode::Strip && mMode != TopoMode::Loops)
        return -1;
    double best = reachPx;
    int found = -1;
    for (const retopo::ConstructRecord& r : mRecords)
    {
        if (r.kind != kind || !r.live)
            continue;
        std::vector<glm::dvec3> knots = toVecs(r.spec.value("knots", json::array()));
        for (size_t i = 0; i < knots.size(); ++i)
            if (auto sp = view.project(knots[i]); sp && visible(knots[i], view) && distPx(*sp, px) < best)
            {
                best = distPx(*sp, px);
                found = int(i);
                if (construct)
                    *construct = r.id;
            }
    }
    return found;
}

int TopologyTool::pickHandle(QPointF px, const ViewInfo& view) const
{
    double best = 11.0;
    int found = -1;
    for (size_t i = 0; i < mXforms.size(); ++i)
    {
        glm::dvec3 w = mXforms[i].pivot + mXforms[i].translate;
        if (auto sp = view.project(w); sp && distPx(*sp, px) < best)
        {
            best = distPx(*sp, px);
            found = int(i);
        }
    }
    return found;
}

int TopologyTool::pickGuide(QPointF px, const ViewInfo& view) const
{
    double best = 8.0;
    int found = -1;
    for (size_t gi = 0; gi < mGuides.size(); ++gi)
    {
        const std::vector<glm::dvec3>& pts = mGuides[gi].points;
        for (size_t i = 0; i + 1 < pts.size(); ++i)
        {
            auto a = view.project(pts[i]), b = view.project(pts[i + 1]);
            if (a && b && visible(pts[i], view))
                if (double d = segmentDistPx(px, *a, *b); d < best)
                {
                    best = d;
                    found = int(gi);
                }
        }
    }
    return found;
}

int TopologyTool::pickPendingStroke(QPointF px, const ViewInfo& view) const
{
    double best = 8.0;
    int found = 0;
    for (const retopo::ConstructRecord& r : mRecords)
    {
        if (r.kind != ConstructKind::Stroke || !r.live)
            continue;
        std::vector<glm::dvec3> pts = toVecs(r.spec.value("path", json::array()));
        for (size_t i = 0; i + 1 < pts.size(); ++i)
        {
            auto a = view.project(pts[i]), b = view.project(pts[i + 1]);
            if (a && b)
                if (double d = segmentDistPx(px, *a, *b); d < best)
                {
                    best = d;
                    found = r.id;
                }
        }
    }
    return found;
}

void TopologyTool::previewConstruct(int id, const json& spec)
{
    const retopo::ConstructRecord* rec = record(id);
    if (!rec)
        return;
    retopo::GenResult gen;
    retopo::GenContext ctx;
    try
    {
        ctx.surfaceMesh = &mRefWorldMesh;
        ctx.surface = &mRefBvh;
        geo::Bounds b = mRefWorldMesh.bounds();
        ctx.edgeLength = edgeLength() > 0.0 ? edgeLength() : std::max(1e-6, glm::length(b.max - b.min) / 40.0);
        gen = retopo::generate(retopo::parseConstructSpec(rec->kind, spec), ctx);
    }
    catch (const std::exception&)
    {
        return;
    }
    if (!gen.ok())
        return;
    // Stitched on its own with the mirror, so the preview is cut at the middle and mirrored like the result.
    geo::Mesh scratch;
    retopo::stitchConstruct(scratch, gen, id, 1e-6, mSymmetry, ctx.edgeLength * 0.35);
    mPreviewId = id;
    mPreviewPos.assign(scratch.pointCapacity(), glm::dvec3(0.0));
    for (Index p = 0; p < scratch.pointCapacity(); ++p)
        if (scratch.pointValid(p))
            mPreviewPos[p] = scratch.position(p);
    mPreviewFaces.clear();
    for (Index f = 0; f < scratch.faceCapacity(); ++f)
        if (scratch.faceValid(f))
            mPreviewFaces.push_back(scratch.facePoints(f));
    mPreviewSpec = spec;
}

bool TopologyTool::wheelConstruct(int id, int delta, bool second, QPointF px, const ViewInfo& view)
{
    const retopo::ConstructRecord* rec = record(id);
    if (!rec)
        return false;
    auto count = [&](size_t i, int fallback) { return i < rec->counts.size() ? rec->counts[i] : fallback; };
    glm::dvec3 hit(0.0);
    surfaceHit(px, view, hit);
    std::vector<int> counts = rec->counts;
    return editConstruct(id, [&](json& spec) {
        switch (rec->kind)
        {
        case ConstructKind::Patch:
        {
            if (second)
            {
                spec["variant"] = spec.value("variant", 0) + delta;
                break;
            }
            json& sides = spec["sides"];
            int nearest = -1;
            double best = std::numeric_limits<double>::max();
            for (size_t i = 0; i < sides.size(); ++i)
                if (!sides[i].value("fixed", false))
                    if (double d = distanceToPolyline(hit, toVecs(sides[i]["points"])); d < best)
                    {
                        best = d;
                        nearest = int(i);
                    }
            // Every side fixed, as on a cap: the layout is the only thing to change.
            if (nearest < 0)
            {
                spec["variant"] = spec.value("variant", 0) + delta;
                break;
            }
            auto bump = [&](int i, int by) { sides[i]["count"] = std::max(1, sides[i].value("count", 1) + by); };
            int opposite = sides.size() == 4 ? (nearest + 2) % 4 : -1;
            if (opposite >= 0 && !sides[opposite].value("fixed", false))
            {
                bump(nearest, delta);
                bump(opposite, delta);
            }
            else
                bump(nearest, 2 * delta);
            break;
        }
        case ConstructKind::Strip:
            if (second)
                spec["rows"] = std::max(1, spec.value("rows", 1) + delta);
            else
                spec["divisions"] = std::max(1, (spec.value("divisions", 0) > 0 ? spec.value("divisions", 0) : count(0, 4)) + delta);
            break;
        case ConstructKind::Stroke: spec["divisions"] = std::max(1, spec.value("divisions", 8) + delta); break;
        case ConstructKind::Region:
        {
            const int faces = spec.value("targetFaces", 0) > 0 ? spec.value("targetFaces", 0) : count(0, 100);
            spec["targetFaces"] = std::max(4, int(std::lround(faces * std::pow(second ? 1.02 : 1.1, delta))));
            break;
        }
        case ConstructKind::Bridge:
            if (second)
                spec["rows"] = std::max(1, (spec.value("rows", 0) > 0 ? spec.value("rows", 0) : count(1, 2)) + delta);
            else
                spec["divisions"] = std::max(1, (spec.value("divisions", 0) > 0 ? spec.value("divisions", 0) : count(0, 4)) + delta);
            break;
        case ConstructKind::Sweep:
            if (second)
                spec["rows"] = std::max(1, (spec.value("rows", 0) > 0 ? spec.value("rows", 0) : count(0, 2)) + delta);
            else
            {
                int span = spec.value("span", 1) + delta;
                spec["span"] = span == 0 ? delta : span;
            }
            break;
        case ConstructKind::Loops:
            if (second)
            {
                // More rings split the same band finer; Width in the toolkit grows it.
                const int rings = spec.value("rings", 3);
                if (spec.value("width", 0.0) <= 0.0)
                    spec["width"] = std::max(1, rings) * spec.value("spacing", 1.0);
                spec["rings"] = std::max(1, rings + delta);
            }
            else
                spec["points"] = std::max(4, (spec.value("points", 0) > 0 ? spec.value("points", 0) : count(0, 16)) + 2 * delta);
            break;
        case ConstructKind::Cylinder:
            if (second)
                spec["rowDensity"] = std::clamp(spec.value("rowDensity", 1.0) + 0.1 * delta, 0.1, 10.0);
            else
            {
                bool capped = spec.value("capStart", false) || spec.value("capEnd", false);
                spec["points"] = std::max(capped ? 4 : 3, spec.value("points", 8) + delta * (capped ? 2 : 1));
            }
            break;
        }
    });
}

std::string TopologyTool::wheelReadout(int id, bool second) const
{
    const retopo::ConstructRecord* rec = record(id);
    if (!rec)
        return {};
    auto count = [&](size_t i) { return i < rec->counts.size() ? rec->counts[i] : 0; };
    const json& spec = rec->spec;
    switch (rec->kind)
    {
    case ConstructKind::Patch:
    {
        if (second)
            return "Variant " + std::to_string(spec.value("variant", 0));
        std::string sides;
        for (int c : rec->counts)
            sides += (sides.empty() ? "" : " x ") + std::to_string(c);
        return sides + " edges";
    }
    case ConstructKind::Strip:
    case ConstructKind::Bridge: return second ? std::to_string(count(1)) + " across" : std::to_string(count(0)) + " along";
    case ConstructKind::Stroke: return std::to_string(spec.value("divisions", 8)) + " edges";
    case ConstructKind::Sweep: return second ? std::to_string(count(0)) + " rows" : "Span " + std::to_string(spec.value("span", 1));
    case ConstructKind::Region: return std::to_string(count(0)) + " faces";
    case ConstructKind::Loops: return second ? std::to_string(spec.value("rings", 3)) + " rings" : std::to_string(count(0)) + " points";
    case ConstructKind::Cylinder:
        if (second)
            return std::format("Row density {:.1f}", spec.value("rowDensity", 1.0));
        return std::to_string(spec.value("points", 8)) + " points";
    }
    return {};
}

// Drawing constructs' own controls

void TopologyTool::drawConstructs(render::FrameState& s, OverlayPainter& p, const ViewInfo& view, bool here) const
{
    const bool mono = viewportDisplay::monotone();
    // With Shift held in Loops, the knot Shift-wheel would change is lit wherever the cursor is.
    int wheelKnot = -1, wheelKnotConstruct = 0;
    if (here && mMode == TopoMode::Loops && (mMods & Qt::ShiftModifier) && mDrag == Drag::None)
        wheelKnot = pickKnot(mCursor, view, &wheelKnotConstruct, 200.0);
    for (const retopo::ConstructRecord& r : mRecords)
    {
        if (!r.live)
            continue;
        if ((r.kind == ConstructKind::Strip && mMode == TopoMode::Strip) || (r.kind == ConstructKind::Loops && mMode == TopoMode::Loops))
        {
            std::vector<glm::dvec3> knots = toVecs(r.spec.value("knots", json::array()));
            json corners = r.spec.value("corners", json::array());
            if (mPreviewId == r.id && !mPreviewSpec.is_null())
                knots = toVecs(mPreviewSpec.value("knots", json::array()));
            drawSurfacePolyline(p, view, knots, r.kind == ConstructKind::Loops || r.spec.value("closed", false), 1.0f, glm::vec4(0.7f, 0.7f, 0.7f, 0.8f), 4.0f);
            for (size_t i = 0; i < knots.size(); ++i)
                if (auto sp = view.project(knots[i]); sp && visible(knots[i], view))
                {
                    bool corner = i < corners.size() && corners[i].is_number() && corners[i].get<int>() != 0;
                    bool hot = (here && distPx(*sp, mCursor) < 9.0) || (r.id == wheelKnotConstruct && int(i) == wheelKnot);
                    float size = hot ? 7.0f : 5.5f;
                    if (corner)
                    {
                        p.rect(QRectF(sp->x() - size, sp->y() - size, size * 2, size * 2), kKnotRim);
                        p.rect(QRectF(sp->x() - size + 1.5, sp->y() - size + 1.5, size * 2 - 3, size * 2 - 3), hot ? kHotColor : kKnotFill);
                    }
                    else
                    {
                        p.disc(*sp, size, kKnotRim, 16);
                        p.disc(*sp, size - 1.5f, hot ? kHotColor : kKnotFill, 16);
                    }
                }
        }
        else if (r.kind == ConstructKind::Stroke)
        {
            std::vector<glm::dvec3> path = toVecs(r.spec.value("path", json::array()));
            drawSurfacePolyline(p, view, path, false, 2.0f, kStroke, 6.0f);
            int divisions = std::max(1, r.spec.value("divisions", 8));
            for (const glm::dvec3& w : retopo::resamplePolyline(path, divisions, false, nullptr))
                if (auto sp = view.project(w); sp && visible(w, view))
                    p.disc(*sp, 3.0f, kStroke, 10);
        }
        else if (r.kind == ConstructKind::Cylinder && (r.id == mCylinder || r.id == mActive))
        {
            json rings = r.spec.value("rings", json::array());
            for (const json& ring : rings)
            {
                glm::dvec3 o = toVecs(json::array({ring["origin"]}))[0];
                if (auto sp = view.project(o); sp && visible(o, view))
                {
                    p.disc(*sp, 5.0f, kKnotRim, 16);
                    p.disc(*sp, 3.5f, kKnotFill, 16);
                }
            }
            if (rings.size() == 1)
            {
                std::string key = r.spec.dump();
                if (key != mRingKey)
                {
                    mRingKey = key;
                    mRing.clear();
                    try
                    {
                        retopo::GenContext ctx;
                        ctx.surfaceMesh = &mRefWorldMesh;
                        ctx.surface = &mRefBvh;
                        retopo::GenResult gen = retopo::generate(retopo::parseConstructSpec(r.kind, r.spec), ctx);
                        if (gen.ok())
                            mRing = gen.positions;
                    }
                    catch (const std::exception&)
                    {
                    }
                }
                drawSurfacePolyline(p, view, mRing, true, 2.0f, kHotColor);
                for (const glm::dvec3& w : mRing)
                    if (auto sp = view.project(w); sp && visible(w, view))
                        p.disc(*sp, 3.5f, kHotColor, 10);
            }
        }
        else if (r.kind == ConstructKind::Patch && r.id == mActive && r.spec.contains("pull") && !r.spec["pull"].is_null())
        {
            glm::dvec3 pull = toVecs(json::array({r.spec["pull"]}))[0];
            if (auto sp = view.project(pull); sp && visible(pull, view))
            {
                p.disc(*sp, 6.0f, kKnotRim, 16);
                p.disc(*sp, 2.5f, kHotColor, 12);
            }
        }
    }

    if (mMode == TopoMode::Region && regionFaceCount() > 0)
    {
        glm::vec4 c = mono ? glm::vec4(0.6f, 0.6f, 0.6f, 0.35f) : glm::vec4(0.9f, 0.45f, 0.05f, 0.35f);
        for (Index f = 0; f < mRegion.size(); ++f)
        {
            if (!mRegion[f] || !mRefWorldMesh.faceValid(f))
                continue;
            std::vector<Index> pts = mRefWorldMesh.facePoints(f);
            for (size_t k = 1; k + 1 < pts.size(); ++k)
                for (Index q : {pts[0], pts[k], pts[k + 1]})
                    s.tris3d.push_back({glm::dvec3(mRefWorldMesh.position(q)), c});
        }
    }

    if (mMode == TopoMode::Handles)
        for (size_t i = 0; i < mXforms.size(); ++i)
        {
            glm::dvec3 w = mXforms[i].pivot + mXforms[i].translate;
            if (auto sp = view.project(w))
            {
                bool hot = (here && distPx(*sp, mCursor) < 11.0) || int(i) == mDragHandle;
                float ring = float(9.0 * mXforms[i].scale);
                std::vector<QPointF> circle;
                for (int k = 0; k < 32; ++k)
                {
                    double a = k / 32.0 * 6.283185307179586 + glm::radians(mXforms[i].rotate);
                    circle.push_back(*sp + QPointF(std::cos(a), std::sin(a)) * ring);
                }
                p.polyline(circle, 1.5f, hot ? kHotColor : kKnotFill, true);
                p.line(*sp, circle.front(), 1.5f, hot ? kHotColor : kKnotFill);
                p.disc(*sp, 4.0f, kKnotRim, 12);
                p.disc(*sp, 2.5f, hot ? kHotColor : kKnotFill, 12);
            }
        }
}
} // namespace lila::ui
