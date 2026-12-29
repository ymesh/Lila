#pragma once

#include "UsdCommon.h"

#include <lila/Curves.h>

#include <pxr/base/gf/vec3f.h>
#include <pxr/base/vt/array.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/timeCode.h>

#include <string>
#include <vector>

/**
 * How a curves prim looks: its widths and the colour of its strands, carried onto Lila's splines as curve::strands reads
 * them. Widths come from primvars:widths or widths. The colour is the bound material's (full, then preview): a plain
 * diffuse color, or its texture looked up at the curves' UVs (primvars surfaceU and surfaceV, one per curve, when the
 * primvar the material names is missing); else displayColor.
 */
namespace lila::usd
{
/** Where values of each interpolation sit for a set of curves: what the counts, type, basis and wrap come to. */
struct CurveLayout
{
    enum class Varying
    {
        Points,  // one per point: linear, periodic and pinned curves, NURBS
        Anchors, // bezier: one per anchor, every third point
        Inner,   // non-periodic bspline and catmullRom: the points but the first and last
    };
    std::vector<size_t> firstPoint, firstVarying; // per curve, and the total last
    Varying varying = Varying::Points;

    CurveLayout(const pxr::VtIntArray& counts, Varying v);
    size_t curves() const { return firstPoint.size() - 1; }
    /** The index into an array of that interpolation for a curve's point; npos when it has no such value. */
    size_t index(const pxr::TfToken& interpolation, size_t curve, size_t point) const;
    /** How many values the interpolation takes. */
    size_t size(const pxr::TfToken& interpolation) const;
    /** The interpolation an array of n values has: the declared one when it fits, else the one that does, or empty. */
    pxr::TfToken fit(const pxr::TfToken& declared, size_t n) const;
};

class CurveLook
{
public:
    CurveLook(const pxr::UsdPrim& prim, CurveLayout layout, double cmPerUnit, pxr::UsdTimeCode t, std::vector<std::string>& warnings);
    /** Gives curve c its widths and colour; from[i] is the prim's point (within the curve) that s.points[i] came from. */
    void apply(curve::Spline& s, size_t c, const std::vector<size_t>& from) const;

private:
    CurveLayout mLayout;
    pxr::VtFloatArray mWidths;
    pxr::TfToken mWidthsAt;
    double mCmPerUnit = 1.0;
    pxr::VtVec3fArray mColors; // linear
    pxr::TfToken mColorsAt;
};
} // namespace lila::usd
