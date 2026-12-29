#include "UsdCurves.h"

#include "UsdMaterials.h"

#include <lila/ImageIO.h>
#include <lila/Paths.h>
#include <lila/Profile.h>

#include <pxr/base/gf/half.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/imaging/hio/image.h>
#include <pxr/imaging/hio/types.h>
#include <pxr/usd/usdGeom/curves.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#include <pxr/usd/usdShade/tokens.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <map>

PXR_NAMESPACE_USING_DIRECTIVE

namespace lila::usd
{
namespace
{
constexpr size_t kNone = size_t(-1);

/** A primvar's values, indices applied, and the interpolation they fit; empty when it is missing or fits none. */
template <class T> VtArray<T> primvarValues(const UsdPrim& prim, const char* name, const CurveLayout& layout, UsdTimeCode t, TfToken* at)
{
    VtArray<T> v;
    const UsdGeomPrimvar p = UsdGeomPrimvarsAPI(prim).FindPrimvarWithInheritance(TfToken(name));
    if (!p || !p.ComputeFlattened(&v, t) || v.empty())
        return {};
    *at = layout.fit(p.GetInterpolation(), v.size());
    return at->IsEmpty() ? VtArray<T>() : v;
}

/** The curves' texture coordinates for a material's primvar. */
VtVec2fArray curveUvs(const UsdPrim& prim, const std::string& name, const CurveLayout& layout, UsdTimeCode t, TfToken* at)
{
    if (VtVec2fArray uv = primvarValues<GfVec2f>(prim, name.c_str(), layout, t, at); !uv.empty())
        return uv;
    // Fuzz and fur carry the UV of the surface they grow from as two floats a curve.
    TfToken atV;
    const VtFloatArray u = primvarValues<float>(prim, "surfaceU", layout, t, at), v = primvarValues<float>(prim, "surfaceV", layout, t, &atV);
    if (u.empty() || u.size() != v.size() || *at != atV)
        return {};
    VtVec2fArray uv(u.size());
    GfVec2f* out = uv.data();
    for (size_t i = 0; i < u.size(); ++i)
        out[i] = GfVec2f(u.cdata()[i], v.cdata()[i]);
    return uv;
}

/** An image as stored, top row first, read by USD's reader; empty when it can't. */
image::Image readHio(const std::string& file)
{
    image::Image img;
    const HioImageSharedPtr in = HioImage::OpenForReading(file, 0, 0, HioImage::Raw, true);
    if (!in)
        return img;
    const HioFormat format = in->GetFormat();
    const HioType type = HioGetHioType(format);
    const int channels = HioGetComponentCount(format);
    const size_t texels = size_t(in->GetWidth()) * size_t(in->GetHeight());
    if (texels == 0 || channels < 1 ||
        (type != HioTypeUnsignedByte && type != HioTypeUnsignedByteSRGB && type != HioTypeUnsignedShort && type != HioTypeHalfFloat && type != HioTypeFloat))
        return img;
    std::vector<unsigned char> raw(texels * HioGetDataSizeOfFormat(format));
    HioImage::StorageSpec to;
    to.width = in->GetWidth();
    to.height = in->GetHeight();
    to.depth = 1;
    to.format = format;
    to.data = raw.data();
    if (!in->Read(to))
        return img;
    auto value = [&](size_t i) {
        switch (type)
        {
        case HioTypeFloat:
            return reinterpret_cast<const float*>(raw.data())[i];
        case HioTypeHalfFloat:
            return float(reinterpret_cast<const GfHalf*>(raw.data())[i]);
        case HioTypeUnsignedShort:
            return float(reinterpret_cast<const uint16_t*>(raw.data())[i]) / 65535.0f;
        default:
            return float(raw[i]) / 255.0f;
        }
    };
    img.width = to.width;
    img.height = to.height;
    img.rgba.assign(texels * 4, 1.0f);
    for (size_t t = 0; t < texels; ++t)
        for (int k = 0; k < 4; ++k)
            if (k < channels || (k < 3 && channels < 3))
                img.rgba[t * 4 + size_t(k)] = value(t * size_t(channels) + size_t(channels < 3 ? 0 : k));
    return img;
}

/** An image as stored, top row first. EXRs go to USD's reader first: textures are often tiled, which Lila's doesn't take. */
image::Image readImage(const std::string& file, std::string* err)
{
    const bool exr = file.ends_with(".exr") || file.ends_with(".EXR");
    auto lila = [&] {
        image::Image img = image::read(utf8Path(file), err);
        return img.width > 0 && img.height > 0 && img.rgba.size() >= size_t(img.width) * size_t(img.height) * 4 ? img : image::Image();
    };
    image::Image img = exr ? readHio(file) : lila();
    return img.width > 0 ? img : exr ? lila() : readHio(file);
}

float srgbToLinear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }

/** Bilinear, V up. repeat wraps around the image; a UDIM tile clamps to its edges. */
GfVec3f sample(const image::Image& img, double u, double v, bool repeat, bool srgb)
{
    const double x = u * img.width - 0.5, y = (1.0 - v) * img.height - 0.5;
    const double fx = std::floor(x), fy = std::floor(y);
    auto fold = [&](double i, int n) { return repeat ? int(i - std::floor(i / n) * n) % n : int(std::clamp(i, 0.0, double(n - 1))); };
    auto texel = [&](double i, double j) {
        const float* p = img.rgba.data() + (size_t(fold(j, img.height)) * size_t(img.width) + size_t(fold(i, img.width))) * 4;
        return srgb ? GfVec3f(srgbToLinear(p[0]), srgbToLinear(p[1]), srgbToLinear(p[2])) : GfVec3f(p[0], p[1], p[2]);
    };
    const float a = float(x - fx), b = float(y - fy);
    return (texel(fx, fy) * (1.0f - a) + texel(fx + 1, fy) * a) * (1.0f - b) + (texel(fx, fy + 1) * (1.0f - a) + texel(fx + 1, fy + 1) * a) * b;
}

/** The texture at each uv, linear; empty when no file of it can be read. UVs with no tile get the fallback. */
VtVec3fArray lookUp(const PreviewColor& c, const VtVec2fArray& uvs, const std::string& where, std::vector<std::string>& warnings)
{
    LILA_ZONE();
    std::map<int, std::vector<size_t>> byTile;
    std::map<int, std::string> files;
    const std::optional<image::UdimPattern> udim = image::udimPattern(c.file, false);
    if (udim)
        for (const auto& [tile, path] : image::findUdimTiles(*udim))
            files[tile] = path;
    else
        files[0] = c.file;
    if (files.empty())
        warnings.push_back(std::format("{}: no tiles of {} found for the curves' colour", where, c.file));
    const GfVec2f* uv = uvs.cdata();
    for (size_t i = 0; i < uvs.size(); ++i)
    {
        if (!std::isfinite(uv[i][0]) || !std::isfinite(uv[i][1]))
            continue;
        const double col = std::floor(uv[i][0]), row = std::floor(uv[i][1]);
        if (!udim)
            byTile[0].push_back(i);
        else if (col >= 0.0 && col < 10.0 && row >= 0.0 && row < 100.0)
            byTile[1001 + int(col) + 10 * int(row)].push_back(i);
    }
    VtVec3fArray out(uvs.size(), c.value);
    GfVec3f* values = out.data();
    bool any = false;
    // One image in memory at a time: these are often 4K and up.
    for (const auto& [tile, at] : byTile)
    {
        const auto file = files.find(tile);
        if (file == files.end())
            continue;
        std::string err;
        const image::Image img = readImage(file->second, &err);
        if (img.width <= 0)
        {
            warnings.push_back(std::format("{}: can't read {} for the curves' colour: {}", where, file->second, err));
            continue;
        }
        any = true;
        for (size_t i : at)
        {
            const double u = udim ? uv[i][0] - std::floor(uv[i][0]) : uv[i][0], v = udim ? uv[i][1] - std::floor(uv[i][1]) : uv[i][1];
            const GfVec3f s = sample(img, u, v, !udim, c.srgb);
            values[i] = GfVec3f(s[0] * c.scale[0] + c.bias[0], s[1] * c.scale[1] + c.bias[1], s[2] * c.scale[2] + c.bias[2]);
        }
    }
    return any ? out : VtVec3fArray();
}
} // namespace

CurveLayout::CurveLayout(const VtIntArray& counts, Varying v) : varying(v)
{
    firstPoint.reserve(counts.size() + 1);
    firstVarying.reserve(counts.size() + 1);
    size_t p = 0, w = 0;
    for (int count : counts)
    {
        firstPoint.push_back(p);
        firstVarying.push_back(w);
        const size_t n = size_t(std::max(0, count));
        p += n;
        w += v == Varying::Points ? n : v == Varying::Anchors ? (n + 2) / 3 : n > 2 ? n - 2 : 0;
    }
    firstPoint.push_back(p);
    firstVarying.push_back(w);
}

size_t CurveLayout::size(const TfToken& interpolation) const
{
    if (interpolation == UsdGeomTokens->constant)
        return 1;
    if (interpolation == UsdGeomTokens->uniform)
        return curves();
    if (interpolation == UsdGeomTokens->varying || interpolation == UsdGeomTokens->faceVarying)
        return firstVarying.back();
    return interpolation == UsdGeomTokens->vertex ? firstPoint.back() : kNone;
}

TfToken CurveLayout::fit(const TfToken& declared, size_t n) const
{
    if (n == 0)
        return {};
    if (size(declared) == n)
        return declared;
    for (const TfToken& t : {UsdGeomTokens->constant, UsdGeomTokens->vertex, UsdGeomTokens->varying, UsdGeomTokens->uniform})
        if (size(t) == n)
            return t;
    return {};
}

size_t CurveLayout::index(const TfToken& interpolation, size_t curve, size_t point) const
{
    if (interpolation == UsdGeomTokens->constant)
        return 0;
    if (interpolation == UsdGeomTokens->uniform)
        return curve;
    if (interpolation == UsdGeomTokens->vertex)
        return firstPoint[curve] + point;
    const size_t first = firstVarying[curve], n = firstVarying[curve + 1] - first;
    if (n == 0)
        return kNone;
    const size_t k = varying == Varying::Points ? point : varying == Varying::Anchors ? point / 3 : point > 0 ? point - 1 : 0;
    return first + std::min(k, n - 1);
}

CurveLook::CurveLook(const UsdPrim& prim, CurveLayout layout, double cmPerUnit, UsdTimeCode t, std::vector<std::string>& warnings)
    : mLayout(std::move(layout)), mCmPerUnit(cmPerUnit)
{
    LILA_ZONE();
    const std::string where = prim.GetPath().GetString();
    // primvars:widths wins over widths, as in UsdImaging.
    mWidths = primvarValues<float>(prim, "widths", mLayout, t, &mWidthsAt);
    if (mWidths.empty())
    {
        const UsdGeomCurves curves(prim);
        if (curves.GetWidthsAttr().Get(&mWidths, t) && !mWidths.empty())
            mWidthsAt = mLayout.fit(curves.GetWidthsInterpolation(), mWidths.size());
        if (!mWidths.empty() && mWidthsAt.IsEmpty())
        {
            warnings.push_back(std::format("{}: {} curve widths don't match its curves and were skipped", where, mWidths.size()));
            mWidths = {};
        }
    }
    // Only strands show a colour, and only curves with widths are strands: the rest needn't read textures.
    if (mWidths.empty())
        return;

    std::optional<GfVec3f> plain;
    for (const TfToken& purpose : {UsdShadeTokens->full, UsdShadeTokens->preview})
    {
        const UsdShadeMaterial m = UsdShadeMaterialBindingAPI(prim).ComputeBoundMaterial(purpose);
        const std::optional<PreviewColor> c = m ? previewColor(m) : std::nullopt;
        if (!c)
            continue;
        if (!c->file.empty())
        {
            if (const VtVec2fArray uvs = curveUvs(prim, c->primvar, mLayout, t, &mColorsAt); !uvs.empty())
                mColors = lookUp(*c, uvs, where, warnings);
            if (!mColors.empty())
                return;
        }
        plain = c->value;
        if (c->file.empty())
        {
            mColors = VtVec3fArray(1, *plain);
            mColorsAt = UsdGeomTokens->constant;
            return;
        }
        break;
    }
    mColors = primvarValues<GfVec3f>(prim, "displayColor", mLayout, t, &mColorsAt);
    if (mColors.empty() && plain)
    {
        mColors = VtVec3fArray(1, *plain);
        mColorsAt = UsdGeomTokens->constant;
    }
}

void CurveLook::apply(curve::Spline& s, size_t c, const std::vector<size_t>& from) const
{
    if (from.size() != s.size())
        return;
    if (!mWidths.empty())
    {
        std::vector<double> w;
        w.reserve(from.size());
        for (size_t p : from)
        {
            const size_t i = mLayout.index(mWidthsAt, c, p);
            w.push_back(i < mWidths.size() ? double(mWidths.cdata()[i]) * mCmPerUnit : 0.0);
        }
        s.pointAttrs[curve::strands::kWidth] = std::move(w);
    }
    if (mColors.empty())
        return;
    const bool perPoint = mColorsAt != UsdGeomTokens->constant && mColorsAt != UsdGeomTokens->uniform;
    for (int k = 0; k < 3; ++k)
    {
        auto value = [&](size_t p) {
            const size_t i = mLayout.index(mColorsAt, c, p);
            return i < mColors.size() ? double(mColors.cdata()[i][k]) : 0.18;
        };
        if (!perPoint)
        {
            s.attrs[curve::strands::kColor[k]] = value(0);
            continue;
        }
        std::vector<double>& v = s.pointAttrs[curve::strands::kColor[k]];
        v.reserve(from.size());
        for (size_t p : from)
            v.push_back(value(p));
    }
}
} // namespace lila::usd
