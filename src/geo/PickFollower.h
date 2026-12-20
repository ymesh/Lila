#pragma once

#include "core/Export.h"

#include "geo/Mesh.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lila::geo
{
class EdgeMatcher;

/** Where picked edges and faces went in an edit. Empty when the edit deleted them, nullopt when that can't be told. */
class PickMap
{
public:
    virtual ~PickMap() = default;
    virtual std::optional<std::vector<Index>> edge(Index old) const = 0;
    virtual std::optional<std::vector<Index>> face(Index old) const = 0;
};

/**
 * Where picked edges and faces went in an edit that was then compacted: the ones standing in their place, which is several
 * when the edit split them, and none when it deleted them. Keeps references to the meshes.
 */
class LILA_SCENE_API PickFollower final : public PickMap
{
public:
    PickFollower(const Mesh& before, const Mesh& after, const MeshRemap& remap);
    ~PickFollower() override;
    PickFollower(const PickFollower&) = delete;
    PickFollower& operator=(const PickFollower&) = delete;

    /** Ids on the mesh after of what edge or face `old` of the mesh before became. */
    std::optional<std::vector<Index>> edge(Index old) const override;
    std::optional<std::vector<Index>> face(Index old) const override;

    /** Face layer tagFaces writes: the base face each one comes from, plus one. Modifiers hand it on to the faces they make. */
    static constexpr const char* kOriginLayer = "lila:pickOrigin";
    /** Tags the mesh before with its own faces, and the mesh after with the faces of the one before they stand for. */
    void tagFaces(Mesh& before, Mesh& after) const;

private:
    struct Added;
    const Added& added() const;

    const Mesh& mBefore;
    const Mesh& mAfter;
    const MeshRemap& mRemap;
    double mTol = 1e-6;
    mutable std::unique_ptr<Added> mAdded;
    mutable std::unique_ptr<EdgeMatcher> mMatcher;
};

/**
 * Where picks on what modifiers made of a mesh went when the mesh under them was edited. Takes the modifiers' result from
 * the mesh before and after, both tagged by PickFollower::tagFaces first. A pick is found where it was, else as the nearest
 * one made from the same base faces, since an edit also moves what a subdivision smooths.
 */
class LILA_SCENE_API TrackedPicks final : public PickMap
{
public:
    /** `alive` holds the tags the edited base mesh still has. */
    TrackedPicks(const Mesh& before, const Mesh& after, const std::unordered_set<int32_t>& alive);
    ~TrackedPicks() override;

    std::optional<std::vector<Index>> edge(Index old) const override;
    std::optional<std::vector<Index>> face(Index old) const override;

private:
    const Mesh& mBefore;
    const Mesh& mAfter;
    const std::unordered_set<int32_t>& mAlive;
    std::unique_ptr<EdgeMatcher> mMatcher;
    // Both meshes' edges by the tags either side of them, and faces by their tag, in id order.
    std::unordered_map<uint64_t, std::vector<Index>> mEdgesWere, mEdges;
    std::unordered_map<int32_t, std::vector<Index>> mFacesWere, mFaces;
};
} // namespace lila::geo
