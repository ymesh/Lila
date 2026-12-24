#include "ui/Isolate.h"

#include "core/Profile.h"
#include "geo/Mesh.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"

#include <map>

namespace lila::ui::isolate
{
namespace
{
const Set* live(const Set* set) { return set && set->active() ? set : nullptr; }

/** Distinct per view and node: instances share one mesh but not their isolation. */
uint64_t maskKey(const Set& set, scene::NodeId id) { return set.version * 0x9E3779B97F4A7C15ull ^ uint64_t(id); }
} // namespace

bool shows(const Set* set, scene::NodeId id) { return !live(set) || set->shows(id); }

std::shared_ptr<const MaskedMesh> masked(const Set* set, scene::NodeId id, const scene::MeshPtr& drawn, int smooth, bool tangents, const SmoothCage* cageWire)
{
    if (!live(set) || !set->isPartial(id) || !drawn)
        return nullptr;
    scene::Graph& g = scene::Graph::current();
    scene::Node* n = g.node(id);
    if (!n)
        return nullptr;
    scene::MeshPtr cage = scene::modifiers::cage(g, id);
    scene::MeshPtr base = smooth > 0 ? n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh) : drawn;
    if (!cage || !base || base->faceCapacity() != cage->faceCapacity())
        return nullptr;
    return maskedRenderMeshFor(drawn, maskKey(*set, id) + uint64_t(smooth), [&] {
        std::vector<uint8_t> faces = set->shownFaces(id, *cage);
        if (smooth <= 0)
            return faces;
        faces = scene::isolation::subdividedFaces(*base, smooth, faces, drawn->faceCapacity());
        // Smoothing the mapping can't follow shows everything rather than nothing.
        if (faces.empty())
            faces.assign(drawn->faceCapacity(), 1);
        return faces;
    }, tangents, cageWire);
}

std::shared_ptr<const scene::isolation::Visibility> visibility(const Set* set, scene::NodeId id, const scene::MeshPtr& cage)
{
    static const auto all = std::make_shared<const scene::isolation::Visibility>();
    if (!live(set) || !set->isPartial(id) || !cage)
        return all;
    struct Entry
    {
        std::weak_ptr<const geo::Mesh> source;
        std::shared_ptr<const scene::isolation::Visibility> vis;
    };
    // Never destroyed: at exit the meshes' owners (extension DLLs among them) may already be unloaded.
    static auto& cache = *new std::map<std::pair<const geo::Mesh*, uint64_t>, Entry>();
    auto key = std::make_pair(cage.get(), maskKey(*set, id));
    if (auto it = cache.find(key); it != cache.end() && it->second.source.lock() == cage)
        return it->second.vis;
    LILA_ZONE();
    // Entries of deleted meshes hold gigabytes on dense meshes, so they go as soon as anything new is cached.
    std::erase_if(cache, [](const auto& kv) { return kv.second.source.expired(); });
    auto vis = std::make_shared<const scene::isolation::Visibility>(scene::isolation::visibility(*cage, set->shownFaces(id, *cage)));
    cache[key] = {cage, vis};
    return vis;
}

std::optional<RayHit> raycast(const Set* set, scene::NodeId id, const scene::MeshPtr& mesh, const glm::dmat4& world, const glm::dvec3& origin,
                              const glm::dvec3& dir, int smooth)
{
    if (!shows(set, id))
        return std::nullopt;
    auto rm = renderMeshFor(mesh);
    if (!rm)
        return std::nullopt;
    auto m = masked(set, id, mesh, smooth);
    return ui::raycast(*rm, world, origin, dir, m ? &m->hiddenTriangles : nullptr);
}

const geo::MeshBvh& ShownBvh::get(const Set* set, scene::NodeId id, const scene::MeshPtr& cage, const glm::dmat4& world)
{
    static const geo::MeshBvh none;
    if (!cage || !shows(set, id))
        return none;
    auto vis = visibility(set, id, cage);
    if (cage == mCage && world == mWorld && vis == mVisibility)
        return mBvh;
    LILA_ZONE();
    mCage = cage;
    mWorld = world;
    mVisibility = vis;
    // Not compacted: hits must carry the cage's own face ids.
    geo::Mesh w = *cage;
    for (glm::dvec3& p : w.positions())
        p = glm::dvec3(world * glm::dvec4(p, 1.0));
    geo::Triangulation tris = geo::triangulate(w);
    if (!vis->all())
    {
        geo::Triangulation shown;
        shown.faceFirst.assign(tris.faceFirst.size(), geo::kInvalid);
        for (size_t t = 0; t < tris.faces.size(); ++t)
        {
            const geo::Index f = tris.faces[t];
            if (!vis->face(f))
                continue;
            if (shown.faceFirst[f] == geo::kInvalid)
                shown.faceFirst[f] = geo::Index(shown.faces.size());
            shown.faces.push_back(f);
            shown.corners.insert(shown.corners.end(), tris.corners.begin() + ptrdiff_t(t * 3), tris.corners.begin() + ptrdiff_t(t * 3 + 3));
        }
        tris = std::move(shown);
    }
    mBvh.build(w, std::move(tris));
    return mBvh;
}
} // namespace lila::ui::isolate
