#include "UsdLoadStates.h"

#include "UsdImport.h"

#include <pxr/usd/kind/registry.h>
#include <pxr/usd/usd/modelAPI.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/relationship.h>
#include <pxr/usd/usdGeom/bboxCache.h>
#include <pxr/usd/usdGeom/gprim.h>
#include <pxr/usd/usdGeom/imageable.h>
#include <pxr/usd/usdGeom/modelAPI.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdSkel/root.h>

PXR_NAMESPACE_USING_DIRECTIVE

namespace lila::usd::loading
{
namespace
{
const Usd_PrimFlagsPredicate kBuilt = UsdPrimIsActive && UsdPrimIsDefined && !UsdPrimIsAbstract;

/** An asset whatever it holds. */
bool standsAlone(const UsdPrim& p)
{
    if (p.IsInstance() || p.IsA<UsdGeomPointInstancer>() || p.IsA<UsdSkelRoot>() || (p.HasAuthoredPayloads() && !p.IsLoaded()))
        return true;
    if (TfToken kind; UsdModelAPI(p).GetKind(&kind) && KindRegistry::IsA(kind, KindTokens->component))
        return true;
    return !lodLevels(p).empty();
}

bool brought(const UsdPrim& p) { return p.HasAuthoredReferences() || p.HasAuthoredPayloads(); }

TfToken authoredPurpose(const UsdPrim& p)
{
    TfToken purpose;
    if (const UsdGeomImageable shown(p); shown)
        shown.GetPurposeAttr().Get(&purpose);
    return purpose;
}

bool helper(const UsdPrim& p)
{
    const TfToken purpose = authoredPurpose(p);
    return purpose == UsdGeomTokens->proxy || purpose == UsdGeomTokens->guide;
}
} // namespace

const char* name(State s)
{
    switch (s)
    {
    case State::Full: return "full";
    case State::Proxy: return "proxy";
    case State::Unloaded: return "unloaded";
    }
    return "full";
}

std::optional<State> parse(std::string_view s)
{
    for (State v : {State::Full, State::Proxy, State::Unloaded})
        if (s == name(v))
            return v;
    return std::nullopt;
}

State States::of(const SdfPath& p) const
{
    if (at.empty())
        return State::Full;
    for (SdfPath q = p; !q.IsEmpty(); q = q.GetParentPath())
    {
        if (auto it = at.find(q); it != at.end())
            return it->second;
        if (q.IsAbsoluteRootPath())
            break;
    }
    return State::Full;
}

void States::set(const SdfPath& p, State s)
{
    // Paths sort with everything below one right after it.
    auto from = at.lower_bound(p), to = from;
    while (to != at.end() && to->first.HasPrefix(p))
        ++to;
    at.erase(from, to);
    if (of(p) != s)
        at[p] = s;
}

bool Assets::holdsAssets(const UsdPrim& prim)
{
    if (auto it = mHolds.find(prim.GetPath()); it != mHolds.end())
        return it->second;
    bool any = false;
    for (const UsdPrim& c : prim.GetFilteredChildren(kBuilt))
        if (!isShading(c) && (standsAlone(c) || brought(c) || holdsAssets(c)))
        {
            any = true;
            break;
        }
    return mHolds[prim.GetPath()] = any;
}

bool Assets::is(const UsdPrim& prim)
{
    if (!prim || prim.IsPseudoRoot() || isShading(prim))
        return false;
    return standsAlone(prim) || prim.IsA<UsdGeomGprim>() || (brought(prim) && !onlyShading(prim) && !holdsAssets(prim));
}

UsdPrim Assets::holding(const UsdPrim& prim)
{
    UsdPrim top;
    for (UsdPrim p = prim; p && !p.IsPseudoRoot(); p = p.GetParent())
        if (is(p))
            top = p;
    return top;
}

void Assets::below(const UsdPrim& prim, std::vector<UsdPrim>& out)
{
    if (!prim.IsPseudoRoot() && (isShading(prim) || helper(prim)))
        return;
    if (is(prim))
    {
        out.push_back(prim);
        return;
    }
    for (const UsdPrim& c : prim.GetFilteredChildren(kBuilt))
        below(c, out);
}

std::vector<UsdPrim> proxies(const UsdPrim& prim)
{
    std::vector<UsdPrim> out;
    UsdPrimRange range(prim, UsdTraverseInstanceProxies(kBuilt));
    for (auto it = range.begin(); it != range.end(); ++it)
        if (it->IsA<UsdGeomGprim>() && UsdGeomImageable(*it).ComputePurpose() == UsdGeomTokens->proxy)
            out.push_back(*it);
    if (!out.empty())
        return out;
    SdfPathVector targets;
    if (const UsdGeomImageable shown(prim); shown && shown.GetProxyPrimRel().GetForwardedTargets(&targets))
        for (const SdfPath& t : targets)
            if (const UsdPrim p = prim.GetStage()->GetPrimAtPath(t); p && t != prim.GetPath())
                for (const UsdPrim& q : UsdPrimRange(p, UsdTraverseInstanceProxies(kBuilt)))
                    if (q.IsA<UsdGeomGprim>())
                        out.push_back(q);
    return out;
}

std::optional<Box> bounds(const UsdPrim& prim, UsdTimeCode t)
{
    const auto box = [](const GfRange3d& r) -> std::optional<Box> {
        if (r.IsEmpty())
            return std::nullopt;
        return Box{{r.GetMin()[0], r.GetMin()[1], r.GetMin()[2]}, {r.GetMax()[0], r.GetMax()[1], r.GetMax()[2]}};
    };
    // Read directly: the cache only trusts hints on model prims.
    VtVec3fArray hint;
    if (UsdGeomModelAPI(prim).GetExtentsHint(&hint, t) || UsdGeomModelAPI(prim).GetExtentsHint(&hint, UsdTimeCode::Default()))
    {
        GfRange3d all;
        for (size_t i = 0; i + 1 < hint.size() && i < 4; i += 2)
            if (const GfRange3d r{GfVec3d(hint[i]), GfVec3d(hint[i + 1])}; !r.IsEmpty())
                all.UnionWith(r);
        if (const auto b = box(all))
            return b;
    }
    UsdGeomBBoxCache cache(t, {UsdGeomTokens->default_, UsdGeomTokens->render}, true);
    return box(cache.ComputeUntransformedBound(prim).ComputeAlignedRange());
}
} // namespace lila::usd::loading
