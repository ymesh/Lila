#pragma once

#include <pxr/usd/sdf/path.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/timeCode.h>

#include <glm/glm.hpp>

#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

/**
 * How much of a live stage's assets is built: in full, as a display-only proxy, or as a bounding box. The states belong
 * to Lila's scene, never to the edit layer.
 */
namespace lila::usd::loading
{
enum class State
{
    Full,     // real objects
    Proxy,    // the file's proxy geometry, or a simplified copy, for display only
    Unloaded, // a bounding box, with payloads unloaded
};

const char* name(State s);
std::optional<State> parse(std::string_view s);

/** Stage space, before Lila's axes and units. */
using Box = std::pair<glm::dvec3, glm::dvec3>;

struct States
{
    /** By prim path; a prim without one takes its nearest ancestor's, and Full without any. */
    std::map<pxr::SdfPath, State> at;
    /** Bounds measured before an asset was unloaded, in the asset's own space. */
    std::map<pxr::SdfPath, Box> boxes;

    State of(const pxr::SdfPath& p) const;
    /** Sets p and everything below it. */
    void set(const pxr::SdfPath& p, State s);
    bool allFull() const { return at.empty(); }
};

/** Finds the assets of one stage as it is composed now; its answers are kept, so make a new one after a change. */
class Assets
{
public:
    /**
     * Whether prim loads as one piece: a component, instance, point instancer, LOD group, SkelRoot or unloaded payload,
     * a referenced or payloaded prim holding no asset but loose geometry, or a loose piece of geometry itself.
     */
    bool is(const pxr::UsdPrim& prim);
    /** The topmost asset at or above prim; an invalid prim when it is a group of assets. */
    pxr::UsdPrim holding(const pxr::UsdPrim& prim);
    /** The topmost assets at and below prim, leaving out proxy and guide geometry. */
    void below(const pxr::UsdPrim& prim, std::vector<pxr::UsdPrim>& out);

private:
    bool holdsAssets(const pxr::UsdPrim& prim);
    std::unordered_map<pxr::SdfPath, bool, pxr::SdfPath::Hash> mHolds;
};

/** The geometry with purpose proxy that stands for prim: below it, or what its proxyPrim relationship names. */
std::vector<pxr::UsdPrim> proxies(const pxr::UsdPrim& prim);

/** The asset's bounds in its own space, from extentsHint, authored extents, or its points. None when it holds nothing. */
std::optional<Box> bounds(const pxr::UsdPrim& prim, pxr::UsdTimeCode t);
} // namespace lila::usd::loading
