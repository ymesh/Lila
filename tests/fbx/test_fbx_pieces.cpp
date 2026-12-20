#include <doctest/doctest.h>

#include "TestUtil.h"
#include "fbx/Fbx.h"
#include "geo/Mesh.h"
#include "math/MathCore.h"
#include "scene/Graph.h"
#include "scene/Modifiers.h"
#include "scene/Morphs.h"

#include <map>
#include <set>

using namespace lila;
using namespace lila::scene;
using namespace fbxtest;

namespace
{
std::map<std::string, const fbx::ExportNode*> byName(const fbx::ExportScene& s)
{
    std::map<std::string, const fbx::ExportNode*> out;
    for (const fbx::ExportNode& n : s.nodes)
        out[n.name] = &n;
    return out;
}

/** Positions of a node's mesh, rounded to 0.001 cm. */
std::set<std::tuple<long, long, long>> positions(const geo::Mesh& m)
{
    std::set<std::tuple<long, long, long>> out;
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
        {
            const glm::dvec3 v = m.position(p) * 1000.0;
            out.insert({std::lround(v.x), std::lround(v.y), std::lround(v.z)});
        }
    return out;
}
} // namespace

TEST_CASE("pieces export as one mesh per piece, or one mesh with a slot per piece")
{
    math::setUpAxis(math::UpAxis::Y);
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Door"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}, {"subdivisionsY", 2}})[0];
    run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}});
    Graph& g = Graph::current();
    fbx::ExportOptions opts;
    {
        const fbx::ExportScene out = fbx::gatherExport(g, {g.find(s)->id()}, opts);
        auto nodes = byName(out);
        REQUIRE(nodes.count("Door_Bottom"));
        REQUIRE(nodes.count("Door_Top"));
        CHECK(!nodes.count("Door"));
        CHECK(nodes["Door_Bottom"]->mesh->numFaces() == 6);
        CHECK(nodes["Door_Top"]->mesh->numFaces() == 5);
        CHECK(nodes["Door_Bottom"]->mesh->cornerAttrs().has(geo::attr::kTangent));
        std::string err;
        CHECK(fbx::writeFbx(out, tempFile("pieces.fbx"), opts, &err));
    }
    run("setAttr", {{"args", {g.node(scene::modifiers::stack(g, g.find(s)->id()).back())->name() + ".layout", 1}}});
    {
        const fbx::ExportScene out = fbx::gatherExport(g, {g.find(s)->id()}, opts);
        auto nodes = byName(out);
        REQUIRE(nodes.count("Door"));
        const std::vector<std::string>& slots = nodes["Door"]->mesh->materialNames();
        REQUIRE(slots.size() == 2);
        CHECK(slots[0].ends_with("_Bottom"));
        CHECK(slots[1].ends_with("_Top"));
        CHECK(nodes["Door"]->mesh->numFaces() == 11);
    }
}

TEST_CASE("skinned pieces keep their weights and a scoped morph goes out on its piece only")
{
    math::setUpAxis(math::UpAxis::Y);
    run("newScene");
    const std::string mesh = run("polyCylinder", {{"name", "Char"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 4}, {"caps", false}})[0];
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, -50, 0)}, {"name", "root"}});
    run("joint", {{"position", v3(0, 50, 0)}, {"name", "head"}});
    run("skinCluster", {{"args", {"root", mesh}}});
    const json split = run("splitPieces", {{"args", {mesh}}, {"by", "height"}, {"height", 0.0}, {"names", "Body,Head"}});
    CHECK(split[0]["addedPoints"] == 0);

    Graph& g = Graph::current();
    const NodeId meshId = g.find(mesh)->id();
    const geo::Mesh base = *scene::modifiers::cage(g, meshId);
    const NodeId morph = morphs::create(g, meshId, "faces");
    auto all = std::make_shared<MorphDeltas>(), upper = std::make_shared<MorphDeltas>();
    for (geo::Index p = 0; p < base.pointCapacity(); ++p)
        if (base.pointValid(p))
        {
            all->indices.push_back(p);
            all->deltas.push_back({1.0, 0.0, 0.0});
            upper->indices.push_back(p);
            upper->deltas.push_back({0.0, 0.0, 1.0});
        }
    morphs::addTarget(g, morph, "Thick", all, 0.0);
    const NodeId smile = morphs::addTarget(g, morph, "Smile", upper, 0.0);
    g.setValue({smile, morphs::kPiece, -1}, int64_t(1));

    fbx::ExportOptions opts;
    opts.kind = fbx::ExportKind::Skeletal;
    opts.animation = false;
    const fbx::ExportScene out = fbx::gatherExport(g, {meshId, g.find("root")->id()}, opts);
    auto nodes = byName(out);
    REQUIRE(nodes.count("Char_Body"));
    REQUIRE(nodes.count("Char_Head"));
    const fbx::ExportNode& body = *nodes["Char_Body"];
    const fbx::ExportNode& head = *nodes["Char_Head"];
    REQUIRE(body.skin);
    REQUIRE(head.skin);
    // Every point of each piece is weighted.
    for (const fbx::ExportNode* n : {&body, &head})
    {
        std::vector<double> sum(n->mesh->numPoints(), 0.0);
        for (const fbx::ExportSkin::Cluster& c : n->skin->clusters)
            for (size_t k = 0; k < c.vertices.size(); ++k)
                sum[size_t(c.vertices[k])] += c.weights[k];
        for (double w : sum)
            CHECK(std::abs(w - 1.0) < 1e-4);
    }
    // The seam ring sits in both pieces at the same place.
    const auto bp = positions(*body.mesh), hp = positions(*head.mesh);
    size_t shared = 0;
    for (const auto& p : hp)
        shared += bp.count(p);
    CHECK(shared == 20);

    REQUIRE(head.morphs);
    REQUIRE(body.morphs);
    std::set<std::string> headNames, bodyNames;
    for (const auto& t : head.morphs->targets)
        headNames.insert(t.name);
    for (const auto& t : body.morphs->targets)
        bodyNames.insert(t.name);
    CHECK(headNames == std::set<std::string>{"Thick", "Smile"});
    CHECK(bodyNames == std::set<std::string>{"Thick"});
}

TEST_CASE("a split plane splits static exports at its height")
{
    math::setUpAxis(math::UpAxis::Y);
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Wall"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}})[0];
    run("splitPlane", {{"args", {s}}, {"height", 30.0}});
    Graph& g = Graph::current();
    const fbx::ExportScene out = fbx::gatherExport(g, {g.find(s)->id()}, fbx::ExportOptions{});
    auto nodes = byName(out);
    REQUIRE(nodes.count("Wall_Bottom"));
    REQUIRE(nodes.count("Wall_Top"));
    double lo = 1e9;
    for (geo::Index p = 0; p < nodes["Wall_Top"]->mesh->pointCapacity(); ++p)
        lo = std::min(lo, nodes["Wall_Top"]->mesh->position(p).y);
    CHECK(std::abs(lo - 30.0) < 1e-6);
}
