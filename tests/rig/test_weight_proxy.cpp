#include "TestUtil.h"

#include "geo/ObjIO.h"
#include "geo/Topology.h"
#include "scene/Skin.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <map>

using namespace rigtest;
using namespace lila::scene;

namespace
{
constexpr int kAround = 24, kRows = 20;
constexpr double kOuter = 12.0, kInner = 10.0, kHalf = 50.0;

/** A closed thick tube: outside, lining, and the hems joining them; a coat sleeve in miniature. */
std::string thickTube()
{
    run("newScene");
    json pts = json::array(), faces = json::array();
    for (int layer = 0; layer < 2; ++layer)
        for (int r = 0; r <= kRows; ++r)
            for (int k = 0; k < kAround; ++k)
            {
                const double a = 2.0 * 3.14159265358979323846 * k / kAround, rad = layer == 0 ? kOuter : kInner;
                pts.push_back({rad * std::cos(a), -kHalf + 2.0 * kHalf * r / kRows, rad * std::sin(a)});
            }
    auto at = [](int layer, int r, int k) { return layer * (kRows + 1) * kAround + r * kAround + (k % kAround); };
    for (int r = 0; r < kRows; ++r)
        for (int k = 0; k < kAround; ++k)
        {
            faces.push_back({at(0, r, k), at(0, r + 1, k), at(0, r + 1, k + 1), at(0, r, k + 1)});
            faces.push_back({at(1, r, k), at(1, r, k + 1), at(1, r + 1, k + 1), at(1, r + 1, k)});
        }
    for (int k = 0; k < kAround; ++k)
    {
        faces.push_back({at(0, 0, k), at(0, 0, k + 1), at(1, 0, k + 1), at(1, 0, k)});
        faces.push_back({at(0, kRows, k), at(1, kRows, k), at(1, kRows, k + 1), at(0, kRows, k + 1)});
    }
    std::string mesh = run("createMesh", {{"points", pts}, {"faces", faces}, {"name", "Sleeve"}});
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, -60, 0)}, {"name", "bone_a"}});
    run("joint", {{"position", v3(0, 0, 0)}, {"name", "bone_b"}});
    run("joint", {{"position", v3(0, 60, 0)}, {"name", "bone_c"}});
    run("skinCluster", {{"args", {"bone_a", mesh}}});
    return mesh;
}

int outerPoint(int r, int k) { return r * kAround + k; }
int innerPoint(int r, int k) { return (kRows + 1) * kAround + r * kAround + k; }
} // namespace

TEST_CASE("a weight proxy is one shell over a thick mesh, with rings at the joints, at the top of the outliner")
{
    std::string mesh = thickTube();
    run("group", {{"args", {mesh}}, {"name", "Character"}});
    std::string proxy = run("createWeightProxy", {{"args", {mesh}}, {"loopsPerBone", 3}});
    CHECK(proxy == "Sleeve_weightProxy");
    const auto& roots = graph().roots();
    CHECK(std::find(roots.begin(), roots.end(), id(proxy)) != roots.end());
    CHECK(graph().selection() == std::vector<NodeId>{id(proxy)});
    mesh = run("weightProxyInfo", {{"args", {proxy}}})["meshes"][0];

    json info = run("weightProxyInfo", {{"args", {mesh}}});
    CHECK(info["proxy"] == proxy);
    CHECK(info["meshes"] == json::array({mesh}));
    CHECK(run("skinInfo", {{"args", {proxy}}})["influences"].size() == 3);

    // Only the outside: no point near the lining.
    MeshPtr m = outMesh(proxy);
    if (std::getenv("LILA_PROXY_DUMP"))
        geo::writeObjFile((std::filesystem::temp_directory_path() / "proxy.obj").string(), *m);
    int nearJoint = 0, total = 0;
    for (geo::Index p = 0; p < m->pointCapacity(); ++p)
    {
        if (!m->pointValid(p))
            continue;
        ++total;
        const glm::dvec3 q = m->position(p);
        // The caps over the open ends reach in to the lining; the rings stay on the outside.
        if (std::abs(q.y) < kHalf - 5.0)
            CHECK(std::hypot(q.x, q.z) > kInner + 0.75);
        nearJoint += std::abs(q.y) < 1.0;
    }
    REQUIRE(total > 20);
    // A loop lands on bone_b's joint, and more sit evenly along each bone (those at +-45 are too near the hems to fit).
    CHECK(nearJoint >= 5);
    for (double y : {-30.0, -15.0, 15.0, 30.0})
    {
        CAPTURE(y);
        int near = 0;
        for (geo::Index p = 0; p < m->pointCapacity(); ++p)
            near += m->pointValid(p) && std::abs(m->position(p).y - y) < 1.5;
        CHECK(near >= 4);
    }
}

TEST_CASE("pushing a proxy gives a thick mesh's outside and lining the same weights; pull goes back")
{
    std::string mesh = thickTube();
    std::string proxy = run("createWeightProxy", {{"args", {mesh}}});
    run("floodSkinWeights", {{"args", {proxy}}, {"influence", "bone_c"}, {"value", 1.0}, {"strict", false}});
    json r = run("pushProxyWeights", {{"args", {proxy}}});
    CHECK(r[mesh].get<int>() == 2 * (kRows + 1) * kAround);
    for (int row : {2, 10, 18})
        for (int k : {0, 7, 15})
        {
            json outer = run("skinPercent", {{"args", {mesh}}, {"vertices", {outerPoint(row, k)}}})[0]["weights"];
            json inner = run("skinPercent", {{"args", {mesh}}, {"vertices", {innerPoint(row, k)}}})[0]["weights"];
            CHECK(outer.value("bone_c", 0.0) == doctest::Approx(1.0).epsilon(1e-3));
            for (auto& [j, w] : outer.items())
                CHECK(inner.value(j, 0.0) == doctest::Approx(w.get<double>()).epsilon(1e-3));
        }
    run("undo");
    CHECK(run("skinPercent", {{"args", {mesh}}, {"vertices", {outerPoint(2, 0)}}})[0]["weights"].value("bone_c", 0.0) < 0.5);

    // Pull: the proxy takes the render mesh's weights back (its bottom is bone_a's).
    run("pullProxyWeights", {{"args", {mesh}}});
    MeshPtr m = outMesh(proxy);
    json all = run("skinPercent", {{"args", {proxy}}});
    for (geo::Index p = 0; p < m->pointCapacity(); ++p)
        if (m->pointValid(p) && m->position(p).y < -40.0)
            CHECK(all[p]["weights"].value("bone_a", 0.0) > 0.5);
}

TEST_CASE("a weight proxy keeps its render meshes through save and load")
{
    std::string mesh = thickTube();
    std::string proxy = run("createWeightProxy", {{"args", {mesh}}});
    auto path = (std::filesystem::temp_directory_path() / "lila_rig_tests" / "proxy.lila").string();
    run("saveScene", {{"args", {path}}});
    run("newScene");
    run("openScene", {{"args", {path}}});
    CHECK(run("weightProxyInfo", {{"args", {proxy}}})["meshes"] == json::array({mesh}));
    CHECK(run("pushProxyWeights", {{"args", {mesh}}}).contains(mesh));
}

TEST_CASE("an unskinned mesh needs joints for its proxy, and is bound on push")
{
    run("newScene");
    std::string mesh = run("polyCylinder", {{"name", "Tube"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 10}, {"caps", true}})[0];
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, -50, 0)}, {"name", "j1"}});
    run("joint", {{"position", v3(0, 50, 0)}, {"name", "j2"}});
    CHECK_THROWS(run("createWeightProxy", {{"args", {mesh}}}));
    std::string proxy = run("createWeightProxy", {{"args", {mesh}}, {"joints", {"j1", "j2"}}});
    CHECK(run("weightProxyInfo", {{"args", {proxy}}})["meshes"] == json::array({mesh}));
    run("pushProxyWeights", {{"args", {proxy}}});
    CHECK(run("skinInfo", {{"args", {mesh}}})["unweighted"] == 0);
}

TEST_CASE("a proxy over a single-sided mesh")
{
    run("newScene");
    std::string mesh = run("polyCylinder", {{"name", "Coat"}, {"radius", 12}, {"height", 100}, {"subdivisionsHeight", 20}, {"caps", false}})[0];
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, -60, 0)}, {"name", "bone_a"}});
    run("joint", {{"position", v3(0, 0, 0)}, {"name", "bone_b"}});
    run("joint", {{"position", v3(0, 60, 0)}, {"name", "bone_c"}});
    run("skinCluster", {{"args", {"bone_a", mesh}}});
    std::string proxy = run("createWeightProxy", {{"args", {mesh}}, {"edgesAround", 10}});
    CHECK(run("weightProxyInfo", {{"args", {proxy}}})["meshes"] == json::array({mesh}));
    // At least edgesAround edges round the limb, so the bone's own loop spacing doesn't leave it a few edges wide.
    MeshPtr m = outMesh(proxy);
    // Faces cut by a plane across the limb: one per edge around it.
    int ring = 0;
    for (geo::Index f = 0; f < m->faceCapacity(); ++f)
    {
        if (!m->faceValid(f))
            continue;
        double lo = 1e300, hi = -1e300;
        for (geo::Index p : m->facePoints(f))
        {
            lo = std::min(lo, m->position(p).y - 20.0);
            hi = std::max(hi, m->position(p).y - 20.0);
        }
        ring += lo < 0.0 && hi >= 0.0;
    }
    CHECK(ring >= 10);
}

namespace
{
/** Faces a horizontal plane at y cuts: the edges round whatever the plane crosses. */
int facesAcross(const geo::Mesh& m, double y)
{
    int n = 0;
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        double lo = 1e300, hi = -1e300;
        for (geo::Index p : m.facePoints(f))
        {
            lo = std::min(lo, m.position(p).y - y);
            hi = std::max(hi, m.position(p).y - y);
        }
        n += lo < 0.0 && hi >= 0.0;
    }
    return n;
}

int mostEdgesAtAPoint(const geo::Mesh& m)
{
    std::vector<int> count(m.pointCapacity(), 0);
    for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
        for (int k = 0; m.edgeValid(e) && k < 2; ++k)
            ++count[m.edgePoint(e, k)];
    return *std::max_element(count.begin(), count.end());
}
} // namespace

TEST_CASE("where legs leave a torso the proxy is closed and mirrored, the torso's edges running down into the legs")
{
    run("newScene");
    std::string torso = run("polyCylinder", {{"name", "Torso"}, {"radius", 14}, {"height", 60}, {"subdivisionsHeight", 12}, {"caps", true}})[0];
    run("move", {{"args", {torso}}, {"by", v3(0, 100, 0)}});
    std::vector<std::string> meshes{torso};
    for (double x : {-9.0, 9.0})
    {
        std::string leg = run("polyCylinder", {{"name", x < 0 ? "LegR" : "LegL"}, {"radius", 5}, {"height", 80}, {"subdivisionsHeight", 16}, {"caps", true}})[0];
        run("move", {{"args", {leg}}, {"by", v3(x, 35, 0)}});
        meshes.push_back(leg);
    }
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, 75, 0)}, {"name", "pelvis"}});
    run("joint", {{"position", v3(0, 100, 0)}, {"name", "spine"}});
    run("joint", {{"position", v3(0, 125, 0)}, {"name", "chest"}});
    for (double x : {-9.0, 9.0})
    {
        const std::string side = x < 0 ? "_r" : "_l";
        run("select", {{"args", {"pelvis"}}});
        run("joint", {{"position", v3(x, 72, 0)}, {"name", "hip" + side}});
        run("joint", {{"position", v3(x, 40, 0)}, {"name", "knee" + side}});
        run("joint", {{"position", v3(x, 5, 0)}, {"name", "ankle" + side}});
    }
    json args = json::array();
    for (const std::string& m : meshes)
        args.push_back(m);
    std::string proxy = run("createWeightProxy", {{"args", args}, {"joints", {"pelvis", "spine", "chest", "hip_r", "knee_r", "ankle_r", "hip_l", "knee_l", "ankle_l"}}});
    MeshPtr m = outMesh(proxy);
    CHECK(geo::boundaryLoops(*m).empty());
    // Mirrored across X: every point has a partner, and only the seam has a few faces that aren't quads.
    int quads = 0, faces = 0;
    for (geo::Index f = 0; f < m->faceCapacity(); ++f)
        if (m->faceValid(f))
        {
            ++faces;
            quads += m->faceSize(f) == 4;
        }
    CHECK(quads >= faces * 9 / 10);
    for (geo::Index p = 0; p < m->pointCapacity(); ++p)
    {
        if (!m->pointValid(p))
            continue;
        const glm::dvec3 q = m->position(p);
        bool partner = false;
        for (geo::Index o = 0; o < m->pointCapacity() && !partner; ++o)
            partner = m->pointValid(o) && glm::length(m->position(o) - glm::dvec3(-q.x, q.y, q.z)) < 1e-3;
        CHECK(partner);
    }
    // The legs' edges all run on into the torso, but for those that turn under the crotch, which its strip makes up for.
    const int torsoAround = facesAcross(*m, 112.7), legsAround = facesAcross(*m, 27.3);
    CHECK(legsAround >= 16);
    CHECK(torsoAround == legsAround);
    CHECK(mostEdgesAtAPoint(*m) <= 5);
}

TEST_CASE("a hand's proxy has a tube round every finger, with a loop at each joint")
{
    run("newScene");
    // A hand built of centimetre blocks: forearm, palm, three fingers a block apart and a thumb off its side.
    auto solid = [](int x, int y, int z) {
        if (y < 0 || y >= 3)
            return false;
        const bool arm = x >= -14 && x < 0 && z >= 3 && z < 8, palm = x >= 0 && x < 9 && z >= 0 && z < 11;
        const bool finger = x >= 9 && x < 20 && z >= 0 && z < 11 && z % 4 != 3, thumb = x >= 2 && x < 5 && z >= 11 && z < 20;
        return arm || palm || finger || thumb;
    };
    json pts = json::array(), faces = json::array();
    std::map<std::array<int, 3>, int> at;
    auto point = [&](int x, int y, int z) {
        const auto [it, added] = at.try_emplace({x, y, z}, int(pts.size()));
        if (added)
            pts.push_back({double(x), double(y), double(z)});
        return it->second;
    };
    for (int x = -14; x < 20; ++x)
        for (int y = 0; y < 3; ++y)
            for (int z = 0; z < 20; ++z)
                for (int axis = 0; solid(x, y, z) && axis < 3; ++axis)
                    for (int side = 0; side < 2; ++side)
                    {
                        std::array<int, 3> n{x, y, z};
                        n[size_t(axis)] += side ? 1 : -1;
                        if (solid(n[0], n[1], n[2]))
                            continue;
                        json face = json::array();
                        for (auto [u, v] : {std::pair{0, 0}, {1, 0}, {1, 1}, {0, 1}})
                        {
                            std::array<int, 3> c{x, y, z};
                            c[size_t(axis)] += side;
                            c[size_t((axis + 1) % 3)] += side ? u : v;
                            c[size_t((axis + 2) % 3)] += side ? v : u;
                            face.push_back(point(c[0], c[1], c[2]));
                        }
                        faces.push_back(face);
                    }
    const std::string mesh = run("createMesh", {{"points", pts}, {"faces", faces}, {"name", "Hand"}});
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(-13, 1.5, 5.5)}, {"name", "arm"}});
    run("joint", {{"position", v3(0, 1.5, 5.5)}, {"name", "wrist"}});
    for (int f = 0; f < 3; ++f)
    {
        run("select", {{"args", {"wrist"}}});
        for (double x : {5.0, 10.5, 14.0, 17.0})
            run("joint", {{"position", v3(x, 1.5, 4.0 * f + 1.5)}, {"name", "finger" + std::to_string(f) + "_" + std::to_string(int(x))}});
    }
    run("select", {{"args", {"wrist"}}});
    for (double z : {9.0, 13.0, 17.0})
        run("joint", {{"position", v3(3.5, 1.5, z)}, {"name", "thumb_" + std::to_string(int(z))}});
    run("skinCluster", {{"args", {"arm", mesh}}});

    for (int loops : {0, 1, 3})
        for (int resolution : {32, 128})
        {
            CAPTURE(loops);
            CAPTURE(resolution);
            const std::string proxy = run("createWeightProxy", {{"args", {mesh}}, {"loopsPerBone", loops}, {"resolution", resolution}});
            const MeshPtr m = outMesh(proxy);
            int open = 0;
            for (geo::Index e = 0; e < m->edgeCapacity(); ++e)
                open += m->edgeValid(e) && m->edgeFaceCount(e) != 2;
            CHECK(open == 0);
            // With no loops between joints one ring on the palm serves the thumb and the fingers, and their poles can share a point.
            CHECK(mostEdgesAtAPoint(*m) <= (loops ? 5 : 6));
            auto ringAt = [&](auto&& near) {
                int n = 0;
                for (geo::Index p = 0; p < m->pointCapacity(); ++p)
                    n += m->pointValid(p) && near(m->position(p));
                return n;
            };
            for (int f = 0; f < 3; ++f)
                for (double x : {14.0, 17.0})
                {
                    CAPTURE(f);
                    CAPTURE(x);
                    CHECK(ringAt([&](const glm::dvec3& p) { return std::abs(p.x - x) < 0.1 && p.z > 4.0 * f - 0.1 && p.z < 4.0 * f + 3.1; }) == 6);
                }
            CHECK(ringAt([](const glm::dvec3& p) { return std::abs(p.z - 17.0) < 0.1; }) == 6);
            run("delete", {{"args", {proxy}}});
        }
}
