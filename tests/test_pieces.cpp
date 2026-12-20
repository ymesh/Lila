#include <doctest/doctest.h>

#include "TestUtil.h"

#include "core/MainQueue.h"
#include "geo/Mesh.h"
#include "geo/Normals.h"
#include "geo/Pieces.h"
#include "geo/Primitives.h"
#include "scene/Components.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/Morphs.h"
#include "scene/Pieces.h"
#include "scene/Transform.h"
#include "ui/MeshCache.h"

#include <array>
#include <map>
#include <set>
#include <numbers>
#include <functional>

using namespace lila;
using json = nlohmann::json;
using namespace testutil;

namespace
{
json pieceArgs(std::initializer_list<json> a) { return {{"args", json(a)}}; }

geo::Mesh shownMesh(const std::string& name)
{
    g().evaluate();
    return *g().find(name)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
}

bool closed(const geo::Mesh& m)
{
    for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e) && m.edgeFaceCount(e) != 2)
            return false;
    return true;
}

/** Each point's averaged corner normal, by position, for comparing the two sides of a seam. */
std::map<std::tuple<long, long, long>, std::vector<glm::vec3>> normalsByPosition(const geo::Mesh& m)
{
    std::span<const glm::vec3> n = m.cornerAttrs().get<glm::vec3>(geo::attr::kNormal);
    std::map<std::tuple<long, long, long>, std::vector<glm::vec3>> out;
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            m.forEachFaceCorner(f, [&](geo::Index c) {
                const glm::dvec3 p = m.position(m.cornerPoint(c)) * 1000.0;
                out[{std::lround(p.x), std::lround(p.y), std::lround(p.z)}].push_back(n[c]);
            });
    return out;
}

/** A closed box from y0 to y1, or open at the bottom. */
std::string box(const std::string& name, double y0, double y1, bool openBottom)
{
    geo::Mesh m = geo::makeCube({.width = 100.0, .height = y1 - y0, .depth = 20.0});
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        m.setPosition(p, m.position(p) + glm::dvec3(0.0, (y0 + y1) / 2, 0.0));
    if (openBottom)
    {
        for (geo::Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f) && m.faceNormal(f).y < -0.9)
                m.removeFace(f);
        m.compact();
    }
    scene::Node* n = g().createNode(*scene::types::find("mesh"), name, scene::kNoNode, false);
    g().setValue({n->id(), scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
    g().evaluate();
    return n->name();
}
/** The faces of one piece of a mesh as its own mesh. */
geo::Mesh pieceMesh(const geo::Mesh& m, int piece)
{
    geo::Mesh out = m;
    for (geo::Index f = 0; f < out.faceCapacity(); ++f)
        if (out.faceValid(f) && geo::pieces::pieceOf(out, f) != piece)
            out.removeFace(f);
    out.removeAllLoose();
    out.compact();
    return out;
}
} // namespace

TEST_CASE("pieces: a level split shades the seam as one and keeps the stack under it")
{
    run("newScene");
    const std::string s = run("polySphere", {{"name", "Ball"}, {"radius", 50.0}, {"subdivisionsAxis", 16}, {"subdivisionsHeight", 8}})[0];
    run("addModifier", {{"args", {s}}, {"kind", "weightedNormals"}});
    const int before = faces(s);
    const json r = run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}});
    CHECK(r[0]["addedPoints"] == 0);
    const json info = run("pieces", pieceArgs({s}));
    REQUIRE(info["pieces"].size() == 2);
    CHECK(info["pieces"][0]["name"] == "Bottom");
    CHECK(info["pieces"][1]["name"] == "Top");
    CHECK(info["pieces"][0]["faces"].get<int>() + info["pieces"][1]["faces"].get<int>() == before);
    CHECK(info["pieces"][0]["collision"] == true);
    CHECK(info["seamEdges"] == 16);

    // The viewport shows two shells, but each seam point shades the same on both sides.
    const geo::Mesh out = shownMesh(s);
    CHECK(out.numPoints() == scene::modifiers::cage(g(), id(s))->numPoints() + 16);
    size_t seamPoints = 0;
    for (const auto& [at, normals] : normalsByPosition(out))
        if (std::get<1>(at) == 0)
        {
            ++seamPoints;
            for (const glm::vec3& n : normals)
                CHECK(glm::length(n - normals.front()) < 1e-4f);
        }
    CHECK(seamPoints == 16);

    // New modifiers go under Pieces.
    run("addModifier", {{"args", {s}}, {"kind", "subdivision"}});
    const std::vector<scene::NodeId> stack = scene::modifiers::stack(g(), id(s));
    CHECK(scene::pieces::isPieces(*g().node(stack.back())));
}

TEST_CASE("pieces: caps close a piece and hiding previews the cutaway without touching exports")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Door"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}, {"subdivisionsY", 2}})[0];
    run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}});
    geo::pieces::SplitOptions o;
    o.capped = [](int id) { return id == 0; };
    const std::vector<geo::pieces::Piece> parts = geo::pieces::split(*scene::modifiers::cage(g(), id(s)), o);
    REQUIRE(parts.size() == 2);
    CHECK(parts[0].capFaces == 1);
    CHECK(closed(parts[0].mesh));
    CHECK(!closed(parts[1].mesh));

    const int shown = shownMesh(s).numFaces();
    run("editPiece", {{"args", {s}}, {"piece", "Top"}, {"hidden", true}});
    CHECK(shownMesh(s).numFaces() < shown);
    // Exports keep the hidden piece; a capped mesh exports through Pieces, so its cap comes too.
    CHECK(scene::modifiers::exportMesh(g(), id(s))->numFaces() == scene::modifiers::cage(g(), id(s))->numFaces() + 1);
    CHECK(scene::modifiers::shownUnlikeExport(g(), id(s)).empty());
}

TEST_CASE("pieces: selected faces become a piece")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Body"}, {"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    scene::components::select(id(s), scene::ComponentMode::Face, {0, 1});
    scene::components::setMode(scene::ComponentMode::Face);
    const json r = run("piecesFromSelection", {{"name", "Head"}});
    CHECK(r[0]["piece"] == "Head");
    const json info = run("pieces", pieceArgs({s}));
    REQUIRE(info["pieces"].size() == 2);
    CHECK(info["pieces"][0]["name"] == "Bottom");
    CHECK(info["pieces"][1]["faces"] == 2);
}

TEST_CASE("pieces: combining split halves welds the seam and turns the inside cap into a cap setting")
{
    run("newScene");
    const std::string bottom = box("Door_Bottom", 0.0, 100.0, false);
    const std::string top = box("Door_Top", 100.0, 200.0, true);
    const int total = faces(bottom) + faces(top);
    const json r = run("combineAsPieces", pieceArgs({bottom, top}));
    CHECK(r["parts"][0]["welded"] == 4);
    CHECK(r["parts"][0]["openBorderPoints"] == 0);
    CHECK(r["capFacesRemoved"] == 1);
    REQUIRE(g().find("Door"));
    const json info = run("pieces", pieceArgs({"Door"}));
    REQUIRE(info["pieces"].size() == 2);
    CHECK(info["pieces"][0]["name"] == "Bottom");
    CHECK(info["pieces"][1]["name"] == "Top");
    CHECK(info["pieces"][0]["cap"] == true);
    CHECK(info["pieces"][1]["cap"] == false);
    CHECK(int(scene::modifiers::cage(g(), id("Door"))->numFaces()) == total - 1);
    CHECK(closed(*scene::modifiers::cage(g(), id("Door"))));
}

TEST_CASE("pieces: a morph scoped to one piece leaves the others and the seam still")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Char"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0}, {"subdivisionsY", 4}})[0];
    run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}, {"names", "Body,Head"}});
    const geo::Mesh base = *scene::modifiers::cage(g(), id(s));
    const scene::NodeId morph = scene::morphs::create(g(), id(s), "faces");
    auto d = std::make_shared<scene::MorphDeltas>();
    for (geo::Index p = 0; p < base.pointCapacity(); ++p)
        if (base.pointValid(p))
        {
            d->indices.push_back(p);
            d->deltas.push_back({0.0, 0.0, 10.0});
        }
    const scene::NodeId t = scene::morphs::addTarget(g(), morph, "Smile", d, 1.0);
    g().setValue({t, scene::morphs::kPiece, -1}, int64_t(1));
    g().setValue({t, scene::morphs::kSeamRings, -1}, int64_t(0));
    g().evaluate();
    const std::vector<float> w = geo::pieces::scopeWeights(base, 1, true, 0);
    const geo::Mesh moved = *scene::modifiers::exportMesh(g(), id(s));
    int still = 0, shifted = 0;
    for (geo::Index p = 0; p < base.pointCapacity(); ++p)
    {
        if (!base.pointValid(p))
            continue;
        const double dz = moved.position(p).z - base.position(p).z;
        const double y = base.position(p).y;
        if (y < 1e-6)
        {
            CHECK(std::abs(dz) < 1e-9); // the body and the seam
            ++still;
        }
        else
        {
            CHECK(std::abs(dz - 10.0) < 1e-9);
            CHECK(w[p] == 1.0f);
            ++shifted;
        }
    }
    CHECK(still > 0);
    CHECK(shifted > 0);

    // Exported targets carry the same scope.
    const std::vector<scene::morphs::Target> targets = scene::morphs::targets(g(), morph);
    REQUIRE(targets.size() == 1);
    for (size_t k = 0; k < targets[0].indices.size(); ++k)
        CHECK(base.position(targets[0].indices[k]).y > 1e-6);
}

TEST_CASE("pieces: seam rings fade a scoped morph in from the seam")
{
    geo::Mesh m = geo::Mesh();
    // A strip of quads along x: faces 0..3 piece 0, 4..7 piece 1.
    for (int i = 0; i <= 8; ++i)
    {
        m.addPoint({double(i), 0.0, 0.0});
        m.addPoint({double(i), 1.0, 0.0});
    }
    std::vector<geo::Index> body, head;
    for (int i = 0; i < 8; ++i)
    {
        const geo::Index f = m.addFace({geo::Index(2 * i), geo::Index(2 * i + 2), geo::Index(2 * i + 3), geo::Index(2 * i + 1)});
        (i < 4 ? body : head).push_back(f);
    }
    geo::pieces::assign(m, body, 0);
    geo::pieces::assign(m, head, 1);
    const std::vector<float> w = geo::pieces::scopeWeights(m, 1, true, 2);
    CHECK(w[0] == 0.0f);    // body
    CHECK(w[8] == 0.0f);    // seam at x=4
    CHECK(w[10] > 0.0f);    // first ring
    CHECK(w[10] < w[12]);   // second ring
    CHECK(w[12] < 1.0f);
    CHECK(w[14] == 1.0f);   // past the rings
    const std::vector<float> open = geo::pieces::scopeWeights(m, 1, false, 2);
    CHECK(open[8] == 1.0f);
    CHECK(open[10] == 1.0f);
}

TEST_CASE("pieces: split by selection and by a plane disc")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Box"}, {"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    scene::components::select(id(s), scene::ComponentMode::Face, {0});
    scene::components::setMode(scene::ComponentMode::Face);
    const json r = run("splitPieces", {{"names", "Body,Lid"}});
    CHECK(r[0]["piece"] == "Lid");
    CHECK(run("pieces", pieceArgs({s}))["pieces"][0]["name"] == "Body");
    scene::components::setMode(scene::ComponentMode::Object);

    // A disc fitted to the cross-section at the origin cuts along the loop already there.
    run("newScene");
    const std::string a = run("polyCylinder", {{"name", "Legs"}, {"radius", 10.0}, {"height", 100.0}, {"subdivisionsHeight", 4}, {"caps", true}})[0];
    json plane = {{"origin", {0.0, 0.0, 0.0}}, {"normal", {0.0, 1.0, 0.0}}, {"radius", 0.0}};
    const json cut = run("splitPieces", {{"args", {a}}, {"by", "plane"}, {"planes", json::array({plane})}});
    CHECK(cut[0]["addedPoints"] == 0);
    const json info = run("pieces", pieceArgs({a}));
    REQUIRE(info["pieces"].size() == 2);
    CHECK(info["pieces"][0]["name"] == "Bottom");
    CHECK(info["pieces"][1]["name"] == "Top");
    CHECK(info["pieces"][0]["faces"] == info["pieces"][1]["faces"]);
}

TEST_CASE("pieces: a split plane cuts its meshes live and moving it splits them again")
{
    run("newScene");
    const std::string a = run("polyCube", {{"name", "WallA"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}})[0];
    const std::string b = run("polyCube", {{"name", "WallB"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}})[0];
    run("setAttr", pieceArgs({b + ".translateX", 200.0}));
    run("addModifier", {{"args", {a}}, {"kind", "weightedNormals"}});
    const std::string plane = run("splitPlane", {{"args", {a, b}}, {"height", 20.0}}).get<std::string>();
    for (const std::string& m : {a, b})
    {
        const json info = run("pieces", pieceArgs({m}));
        CHECK(info["plane"] == plane);
        REQUIRE(info["pieces"].size() == 2);
        CHECK(info["pieces"][1]["name"] == "Top");
        // Two shells, cut at the plane's height.
        const geo::Mesh out = shownMesh(m);
        double lowTop = 1e9;
        for (geo::Index p = 0; p < out.pointCapacity(); ++p)
            if (out.pointValid(p) && out.position(p).y > 0.0)
                lowTop = std::min(lowTop, out.position(p).y);
        CHECK(std::abs(lowTop - 20.0) < 1e-6);
    }
    // Seam normals match on both sides of the live cut.
    for (const auto& [at, normals] : normalsByPosition(shownMesh(a)))
        if (std::abs(std::get<1>(at) - 20000) <= 1)
            for (const glm::vec3& n : normals)
                CHECK(glm::length(n - normals.front()) < 1e-4f);

    run("setAttr", pieceArgs({plane + ".translateY", -50.0}));
    double lowTop = 1e9;
    const geo::Mesh moved = shownMesh(b);
    for (geo::Index p = 0; p < moved.pointCapacity(); ++p)
        if (moved.pointValid(p) && moved.position(p).y > -50.5)
            lowTop = std::min(lowTop, moved.position(p).y);
    CHECK(std::abs(lowTop + 50.0) < 1e-6);
    // The base mesh stays uncut.
    CHECK(scene::modifiers::cage(g(), id(b))->numFaces() == 6);

    // Moving the mesh keeps the cut at the plane's world height.
    run("setAttr", pieceArgs({b + ".translateY", 40.0}));
    mainq::drain();
    lowTop = 1e9;
    const geo::Mesh lifted = shownMesh(b);
    for (geo::Index p = 0; p < lifted.pointCapacity(); ++p)
        if (lifted.pointValid(p) && lifted.position(p).y > -90.5)
            lowTop = std::min(lowTop, lifted.position(p).y);
    CHECK(std::abs(lowTop + 90.0) < 1e-6);

    run("assignSplitPlane", {{"args", {plane, b}}, {"remove", true}});
    CHECK(run("pieces", pieceArgs({b}))["plane"].is_null());
    CHECK(shownMesh(b).numFaces() == 6);
}

TEST_CASE("pieces: a bounded split plane cuts only within its rectangle, an unbound one everywhere")
{
    run("newScene");
    const std::string near = run("polyCube", {{"name", "Near"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}})[0];
    const std::string far = run("polyCube", {{"name", "Far"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}})[0];
    run("setAttr", pieceArgs({far + ".translateX", 1000.0}));
    const std::string plane = run("splitPlane", {{"args", {near}}, {"height", 0.0}}).get<std::string>();
    run("assignSplitPlane", pieceArgs({plane, far}));
    CHECK(shownMesh(near).numFaces() == 10);
    CHECK(shownMesh(far).numFaces() == 6);
    run("setAttr", pieceArgs({plane + ".unbound", true}));
    mainq::drain();
    CHECK(shownMesh(far).numFaces() == 10);
}

TEST_CASE("pieces: applying the stack keeps Pieces and bakes only what is under it")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Door"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}, {"subdivisionsY", 2}})[0];
    run("addModifier", {{"args", {s}}, {"kind", "subdivision"}});
    run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}});
    const std::vector<scene::NodeId> before = scene::modifiers::stack(g(), id(s));
    run("applyModifier", pieceArgs({g().node(before.back())->name()}));
    const std::vector<scene::NodeId> after = scene::modifiers::stack(g(), id(s));
    REQUIRE(after.size() == 1);
    CHECK(scene::pieces::isPieces(*g().node(after[0])));
    // The split is the base now: both pieces separate, the bottom's cap built in and switched off so it isn't made twice.
    const geo::Mesh base = *scene::modifiers::cage(g(), id(s));
    CHECK(geo::pieces::seamEdges(base).empty());
    CHECK(closed(pieceMesh(base, 0)));
    const json info = run("pieces", pieceArgs({s}));
    CHECK(info["pieces"][0]["cap"] == false);
    CHECK(info["pieces"][1]["name"] == "Top");
    CHECK(shownMesh(s).numFaces() == base.numFaces());
    run("bakeModifierStack", pieceArgs({s}));
    CHECK(scene::pieces::isPieces(*g().node(scene::modifiers::stack(g(), id(s)).back())));
}

TEST_CASE("pieces: a split leaves no empty pieces, and every piece takes collision")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Box"}, {"width", 100.0}, {"height", 100.0}, {"depth", 100.0}})[0];
    scene::components::select(id(s), scene::ComponentMode::Face, {0, 1, 2, 3, 4, 5});
    scene::components::setMode(scene::ComponentMode::Face);
    run("splitPieces", {{"names", "Body,All"}});
    scene::components::select(id(s), scene::ComponentMode::Face, {0, 1});
    run("splitPieces", {{"names", ",Lid"}});
    scene::components::setMode(scene::ComponentMode::Object);
    const json info = run("pieces", pieceArgs({s}));
    REQUIRE(info["pieces"].size() == 2);
    CHECK(info["pieces"][0]["faces"] == 4);
    CHECK(info["pieces"][1]["faces"] == 2);
    CHECK(info["pieces"][0]["collision"] == true);
    CHECK(info["pieces"][1]["collision"] == true);
}

TEST_CASE("pieces: caps close halves that meet without sharing edges")
{
    run("newScene");
    // One mesh of two unwelded shells, the bottom open at its top and the top open at its bottom.
    geo::Mesh m;
    for (int half = 0; half < 2; ++half)
    {
        geo::Mesh b = geo::makeCube({.width = 100.0, .height = 100.0, .depth = 20.0});
        for (geo::Index p = 0; p < b.pointCapacity(); ++p)
            b.setPosition(p, b.position(p) + glm::dvec3(0.0, half == 0 ? -50.0 : 50.0, 0.0));
        for (geo::Index f = 0; f < b.faceCapacity(); ++f)
            if (b.faceValid(f) && b.faceNormal(f).y * (half == 0 ? 1.0 : -1.0) > 0.9)
                b.removeFace(f);
        b.removeAllLoose();
        b.compact();
        m.append(b);
    }
    scene::Node* n = g().createNode(*scene::types::find("mesh"), "Halves", scene::kNoNode, false);
    g().setValue({n->id(), scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
    run("splitPieces", {{"args", {"Halves"}}, {"by", "height"}, {"height", 0.0}});
    run("editPiece", {{"args", {"Halves"}}, {"piece", "Bottom"}, {"cap", true}});
    geo::pieces::SplitOptions o;
    o.capped = [](int id) { return id == 0; };
    const std::vector<geo::pieces::Piece> parts = geo::pieces::split(*scene::modifiers::cage(g(), id("Halves")), o);
    REQUIRE(parts.size() == 2);
    CHECK(parts[0].capFaces == 1);
    CHECK(closed(parts[0].mesh));
}

TEST_CASE("pieces: splitting again after deleting the Pieces modifier gives two pieces")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Door"}, {"width", 100.0}, {"height", 200.0}, {"depth", 10.0}, {"subdivisionsY", 2}})[0];
    scene::components::select(id(s), scene::ComponentMode::Face, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
    scene::components::setMode(scene::ComponentMode::Face);
    run("splitPieces");
    run("removeModifier", pieceArgs({g().node(scene::pieces::find(g(), id(s)))->name()}));
    scene::components::select(id(s), scene::ComponentMode::Face, {0, 1});
    run("splitPieces");
    scene::components::setMode(scene::ComponentMode::Object);
    const json info = run("pieces", pieceArgs({s}));
    REQUIRE(info["pieces"].size() == 2);
    CHECK(info["pieces"][0]["faces"] == 8);
    CHECK(info["pieces"][1]["faces"] == 2);
    CHECK(info["pieces"][0]["name"] == "Bottom");
    CHECK(info["pieces"][1]["name"] == "Top");
}


TEST_CASE("pieces: a cap profile insets and raises the cap")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Pillar"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0}, {"subdivisionsY", 2}})[0];
    run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", 10.0}, {"capHeight", 5.0}});
    const geo::Mesh bottom = pieceMesh(shownMesh(s), 0);
    CHECK(closed(bottom));
    CHECK(bottom.numFaces() == 14); // 5 sides, the inset ring, the raised top and its 4 walls
    CHECK(std::abs(bottom.bounds().max.y - 5.0) < 1e-6);
    const json info = run("pieces", pieceArgs({s}));
    CHECK(info["pieces"][0]["capInset"] == 10.0);
}

TEST_CASE("pieces: a modifier above Pieces works on one cap, live and on export")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Pillar"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0}, {"subdivisionsY", 2}})[0];
    run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}});
    const std::string mod = run("addPieceModifier", {{"args", {s}}, {"piece", "Bottom"}, {"kind", "extrude"}, {"faces", "cap"}}).get<std::string>();
    run("setAttr", pieceArgs({mod + ".thickness", 7.0}));
    const std::vector<scene::NodeId> stack = scene::modifiers::stack(g(), id(s));
    CHECK(scene::pieces::isPieces(*g().node(stack[stack.size() - 2])));
    const geo::Mesh bottom = pieceMesh(shownMesh(s), 0);
    CHECK(closed(bottom));
    CHECK(std::abs(bottom.bounds().max.y - 7.0) < 1e-6);
    // The top piece is left as it was.
    CHECK(std::abs(pieceMesh(shownMesh(s), 1).bounds().min.y) < 1e-6);
    // Exports run Pieces and the extrude too.
    const geo::Mesh exported = *scene::modifiers::exportMesh(g(), id(s));
    CHECK(std::abs(pieceMesh(exported, 0).bounds().max.y - 7.0) < 1e-6);
    // A hidden piece is still exported.
    run("editPiece", {{"args", {s}}, {"piece", "Top"}, {"hidden", true}});
    CHECK(pieceMesh(*scene::modifiers::exportMesh(g(), id(s)), 1).numFaces() == 5);
}

TEST_CASE("pieces: a modifier on a whole piece leaves the others alone")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Box"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0}, {"subdivisionsY", 2}})[0];
    run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}});
    run("addPieceModifier", {{"args", {s}}, {"piece", "Top"}, {"kind", "subdivision"}, {"faces", "wholePiece"}});
    const geo::Mesh out = shownMesh(s);
    CHECK(pieceMesh(out, 0).numFaces() == 5);
    CHECK(pieceMesh(out, 1).numFaces() == 20);
}

TEST_CASE("pieces: a cap runs through the modifiers under Pieces and stays joined to its piece")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Pillar"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0}, {"subdivisionsY", 2}})[0];
    run("autoBevel", pieceArgs({s}));
    run("addModifier", {{"args", {s}}, {"kind", "subdivision"}, {"params", {{"levels", 1}}}});
    run("splitPieces", {{"args", {s}}, {"by", "height"}, {"height", 0.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", 10.0}, {"capHeight", 5.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Top"}, {"hidden", true}});
    const geo::Mesh bottom = pieceMesh(shownMesh(s), 0);
    CHECK(closed(bottom));
    std::map<geo::Index, int> sizes;
    for (geo::Index f = 0; f < bottom.faceCapacity(); ++f)
        if (bottom.faceValid(f))
            ++sizes[bottom.faceSize(f)];
    // Subdivided like the rest of the piece: quads only, raised to the cap's height.
    CHECK(sizes.size() == 1);
    CHECK(sizes.begin()->first == 4);
    CHECK(bottom.bounds().max.y > 4.0);
    // Exports carry the same cap.
    CHECK(closed(pieceMesh(*scene::modifiers::exportMesh(g(), id(s)), 0)));
}

TEST_CASE("pieces: applying the stack in any order keeps the capped result on screen")
{
    auto build = [] {
        run("newScene");
        const std::string s = run("polyCube", {{"name", "Pillar"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0},
                                               {"subdivisionsX", 2}, {"subdivisionsZ", 2}, {"subdivisionsY", 3}})[0];
        run("autoBevel", {{"args", {s}}, {"offset", 1.0}});
        run("addModifier", {{"args", {s}}, {"kind", "subdivision"}, {"params", {{"levels", 1}}}});
        run("splitPlane", {{"args", {s}}, {"height", 10.0}});
        run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", 8.0}, {"capHeight", 4.0}});
        return s;
    };
    auto names = [](const std::string& s) {
        std::vector<std::string> out;
        for (scene::NodeId m : scene::modifiers::stack(g(), id(s)))
            out.push_back(g().node(m)->path());
        return out;
    };
    auto same = [](const geo::Mesh& a, const geo::Mesh& b) {
        return a.numFaces() == b.numFaces() && a.numPoints() == b.numPoints() && glm::length(a.bounds().max - b.bounds().max) < 1e-6;
    };
    std::string s = build();
    const geo::Mesh live = shownMesh(s);
    const geo::Mesh bottom = pieceMesh(live, 0);
    CHECK(closed(bottom));
    for (geo::Index f = 0; f < bottom.faceCapacity(); ++f)
        if (bottom.faceValid(f))
            CHECK(bottom.faceSize(f) == 4);

    run("applyAllModifiers", pieceArgs({s}));
    CHECK(same(shownMesh(s), live));
    CHECK(closed(pieceMesh(shownMesh(s), 0)));

    s = build();
    for (const std::string& m : names(s))
    {
        run("applyModifier", pieceArgs({m}));
        CHECK(same(shownMesh(s), live));
        CHECK(closed(pieceMesh(shownMesh(s), 0)));
    }

    // Moved along with its plane, the mesh is cut in the same place and keeps its cap.
    s = build();
    run("applyModifier", pieceArgs({names(s)[1]}));
    const std::string plane = run("pieces", pieceArgs({s}))["plane"].get<std::string>();
    for (const std::string& n : {s, plane})
    {
        run("setAttr", pieceArgs({n + ".translateX", 1234.567}));
        run("setAttr", pieceArgs({n + ".translateY", g().node(id(n))->as<glm::dvec3>(scene::Transform::kTranslate).y + 77.7}));
        run("setAttr", pieceArgs({n + ".rotateY", 33.3}));
    }
    mainq::drain();
    CHECK(same(shownMesh(s), live));

    // Other cap settings start again from the mesh as it is.
    s = build();
    run("applyModifier", pieceArgs({names(s)[1]}));
    run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"capHeight", 9.0}});
    CHECK(std::abs(pieceMesh(shownMesh(s), 0).bounds().max.y - 19.0) < 0.2);
    CHECK(closed(pieceMesh(shownMesh(s), 0)));
}

TEST_CASE("pieces: a cap's border stays level with the cut wherever the split plane is")
{
    for (const double height : {-30.0, 10.0, 33.0, 34.5, 60.0, 98.0})
    {
        CAPTURE(height);
        run("newScene");
        const std::string s = run("polyCube", {{"name", "Pillar"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0},
                                               {"subdivisionsX", 2}, {"subdivisionsZ", 2}, {"subdivisionsY", 3}})[0];
        run("autoBevel", {{"args", {s}}, {"offset", 1.0}});
        run("addModifier", {{"args", {s}}, {"kind", "subdivision"}, {"params", {{"levels", 2}}}});
        run("splitPlane", {{"args", {s}}, {"height", height}});
        run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", 8.0}, {"capHeight", 4.0}});
        const geo::Mesh bottom = pieceMesh(shownMesh(s), 0);
        CHECK(closed(bottom));
        const std::span<const bool> cap = bottom.faceAttrs().get<bool>(geo::pieces::kCapLayer);
        REQUIRE(!cap.empty());
        double lowest = 1e9;
        for (geo::Index f = 0; f < bottom.faceCapacity(); ++f)
            if (bottom.faceValid(f) && cap[f])
                for (geo::Index p : bottom.facePoints(f))
                    lowest = std::min(lowest, bottom.position(p).y);
        CHECK(lowest == doctest::Approx(height).epsilon(1e-4));
    }
}

TEST_CASE("pieces: an inset wider than a rounded corner closes to a sharp one")
{
    geo::Mesh m;
    std::vector<geo::Index> ring;
    for (int corner = 0; corner < 4; ++corner)
        for (int k = 0; k <= 4; ++k)
        {
            const double a = glm::radians(corner * 90.0 + k * 22.5);
            const glm::dvec2 c(corner == 0 || corner == 3 ? 48.0 : -48.0, corner < 2 ? 48.0 : -48.0);
            ring.push_back(m.addPoint({c.x + 2.0 * std::cos(a), 0.0, -(c.y + 2.0 * std::sin(a))}));
        }
    const geo::Index f = m.addFace(ring);
    const geo::Index inner = geo::pieces::insetFace(m, f, 10.0);
    REQUIRE(inner != geo::kInvalid);
    CHECK(m.faceSize(inner) == 4);
    for (geo::Index p : m.facePoints(inner))
    {
        CHECK(std::abs(std::abs(m.position(p).x) - 40.0) < 1e-6);
        CHECK(std::abs(std::abs(m.position(p).z) - 40.0) < 1e-6);
    }
}

TEST_CASE("pieces: the viewport's wire has no lines from a hidden piece or the uncut mesh")
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Pillar"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0},
                                                 {"subdivisionsX", 2}, {"subdivisionsZ", 2}, {"subdivisionsY", 3}})[0];
    // Detail on the top that a wire laid from the uncut mesh would drop onto the cap.
    const geo::Mesh box = *scene::modifiers::cage(g(), id(s));
    scene::components::Ids up;
    for (geo::Index f = 0; f < box.faceCapacity(); ++f)
        if (box.faceValid(f) && box.faceNormal(f).y > 0.9)
            up.push_back(f);
    scene::components::setMode(scene::ComponentMode::Face);
    scene::components::select(id(s), scene::ComponentMode::Face, up);
    run("polyInset", {{"thickness", 20.0}});
    scene::components::setMode(scene::ComponentMode::Object);
    run("splitPlane", {{"args", {s}}, {"height", 10.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", 8.0}, {"capHeight", 4.0}});
    run("editPiece", {{"args", {s}}, {"piece", "Top"}, {"hidden", true}});
    mainq::drain();

    // Pieces alone: the mesh is drawn with its own edges.
    auto shown = [&] {
        g().evaluate();
        return g().node(id(s))->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    };
    CHECK_FALSE(ui::modifiersAddEdges(scene::pieces::wireCage(g(), id(s)), shown()));

    // With a stack under it: the edges of the low-poly capped piece, and nothing from above the cut.
    run("autoBevel", {{"args", {s}}, {"offset", 1.0}});
    run("addModifier", {{"args", {s}}, {"kind", "subdivision"}});
    const scene::MeshPtr result = shown();
    const scene::MeshPtr wire = scene::pieces::wireCage(g(), id(s));
    CHECK(wire == scene::pieces::wireCage(g(), id(s)));
    CHECK(closed(*wire));
    CHECK(wire->bounds().max.y == doctest::Approx(result->bounds().max.y));
    const ui::ModifierWire lines = ui::modifierWireFor(wire, result);
    REQUIRE(lines.real);
    // Inside the cap's panel the only lines are its cross.
    int inside = 0;
    for (const glm::vec3& p : lines.real->edgePoints)
        if (p.y > result->bounds().max.y - 0.2 && std::max(std::abs(p.x), std::abs(p.z)) < 38.0f)
        {
            ++inside;
            CHECK(std::min(std::abs(p.x), std::abs(p.z)) < 0.05f);
        }
    CHECK(inside > 0);
}

namespace
{
struct CapUvReport
{
    int overlapping = 0, onOthers = 0, islands = 0;
    double scale = 0.0;
    glm::vec2 lo{1e9f}, hi{-1e9f};
};

/** Samples the caps' uv triangles on a fine grid, offset so no sample lies on an edge. */
CapUvReport capUvs(const geo::Mesh& m, std::string_view set)
{
    CapUvReport out;
    const std::span<const glm::vec2> uv = m.cornerAttrs().get<glm::vec2>(set);
    const std::span<const bool> cap = m.faceAttrs().get<bool>(geo::pieces::kCapLayer);
    REQUIRE(uv.size() == m.cornerCapacity());
    std::map<std::pair<int, int>, int> mine, others;
    double a2 = 0.0, a3 = 0.0;
    std::map<geo::Index, geo::Index> parent;
    std::function<geo::Index(geo::Index)> find = [&](geo::Index f) { return parent[f] == f ? f : parent[f] = find(parent[f]); };
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f) && cap[f])
            parent[f] = f;
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        std::vector<glm::dvec2> p;
        std::vector<glm::dvec3> x;
        m.forEachFaceCorner(f, [&](geo::Index c) {
            p.push_back(glm::dvec2(uv[c]));
            x.push_back(m.position(m.cornerPoint(c)));
            if (!cap[f])
                return;
            out.lo = glm::min(out.lo, uv[c]);
            out.hi = glm::max(out.hi, uv[c]);
            const geo::Index r = m.cornerRadial(c);
            if (r != c && cap[m.cornerFace(r)] && glm::length(uv[c] - uv[m.cornerNext(r)]) < 1e-5f && glm::length(uv[m.cornerNext(c)] - uv[r]) < 1e-5f)
                parent[find(f)] = find(m.cornerFace(r));
        });
        std::set<std::pair<int, int>> cells;
        constexpr double kGrid = 700.0;
        for (size_t i = 2; i < p.size(); ++i)
        {
            const glm::dvec2 a = p[0], b = p[i - 1], c = p[i];
            const double area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
            if (cap[f])
            {
                CHECK(area > -1e-9);
                a2 += area;
                a3 += glm::length(glm::cross(x[i - 1] - x[0], x[i] - x[0]));
            }
            const glm::dvec2 lo = glm::min(a, glm::min(b, c)) * kGrid, hi = glm::max(a, glm::max(b, c)) * kGrid;
            for (int v = int(std::floor(lo.y)); v <= int(hi.y); ++v)
                for (int u = int(std::floor(lo.x)); u <= int(hi.x); ++u)
                {
                    const glm::dvec2 s = glm::dvec2(u + 0.5137, v + 0.4871) / kGrid;
                    auto side = [&](glm::dvec2 q, glm::dvec2 r) { return ((r.x - q.x) * (s.y - q.y) - (r.y - q.y) * (s.x - q.x)) * area > 1e-14; };
                    if (side(a, b) && side(b, c) && side(c, a))
                        cells.insert({u, v});
                }
        }
        for (const auto& c : cells)
            ++(cap[f] ? mine : others)[c];
    }
    for (const auto& [c, n] : mine)
    {
        out.overlapping += n > 1;
        out.onOthers += others.contains(c);
    }
    for (const auto& [f, p] : parent)
        out.islands += find(f) == f;
    out.scale = std::sqrt(a2 / a3);
    return out;
}

/** The mesh's uvs in set, laid out with each side of the box 0.2 wide in the lower part of the tile. */
std::string uvPillar(bool full)
{
    run("newScene");
    const std::string s = run("polyCube", {{"name", "Pillar"}, {"width", 100.0}, {"height", 200.0}, {"depth", 100.0},
                                           {"subdivisionsX", 2}, {"subdivisionsZ", 2}, {"subdivisionsY", 3}})[0];
    geo::Mesh m = *scene::modifiers::cage(g(), id(s));
    for (const char* set : {"uv0", "uv1"})
    {
        const double scale = full ? 0.0025 : 0.001;
        std::span<glm::vec2> uv = m.cornerAttrs().getOrAdd<glm::vec2>(set);
        for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            const glm::dvec3 n = m.faceNormal(f);
            const glm::dvec3 u = std::abs(n.y) > 0.5 ? glm::dvec3(1, 0, 0) : glm::normalize(glm::cross(glm::dvec3(0, 1, 0), n)), v = glm::cross(n, u);
            const int slot = n.x > 0.5 ? 0 : n.x < -0.5 ? 1 : n.z > 0.5 ? 2 : n.z < -0.5 ? 3 : n.y > 0.5 ? 4 : 5;
            m.forEachFaceCorner(f, [&](geo::Index c) {
                const glm::dvec3 p = m.position(m.cornerPoint(c));
                const glm::dvec2 at(glm::dot(p, u) + 50.0, glm::dot(p, v) + (slot < 4 ? 100.0 : 50.0));
                const glm::dvec2 origin = slot < 4 ? glm::dvec2(slot * 100.0, 0.0) : glm::dvec2((slot - 4) * 200.0, 200.0);
                const glm::dvec2 stretch = full && slot > 3 ? glm::dvec2(2.0, 2.0) : glm::dvec2(1.0);
                uv[c] = glm::vec2((origin + at * stretch) * scale);
            });
        }
    }
    scene::Node* n = g().createNode(*scene::types::find("mesh"), "Wrapped", scene::kNoNode, false);
    g().setValue({n->id(), scene::MeshNode::kInMesh, -1}, scene::MeshPtr(std::make_shared<geo::Mesh>(std::move(m))));
    run("delete", pieceArgs({s}));
    return "Wrapped";
}
} // namespace

TEST_CASE("pieces: a cap unfolds into one uv island at the mesh's scale, in free space, in every uv set")
{
    // Round and concave outlines too, straight from the geometry.
    for (const int sides : {4, 5, 8, 32})
    {
        CAPTURE(sides);
        geo::Mesh m;
        std::vector<geo::Index> low, high;
        for (int i = 0; i < sides; ++i)
        {
            const double a = 2.0 * std::numbers::pi * i / sides;
            low.push_back(m.addPoint({40.0 * std::cos(a), 0.0, -40.0 * std::sin(a)}));
            high.push_back(m.addPoint({40.0 * std::cos(a), 50.0, -40.0 * std::sin(a)}));
        }
        const double edge = 80.0 * std::sin(std::numbers::pi / sides);
        for (int i = 0; i < sides; ++i)
            m.addFace(std::array<geo::Index, 4>{low[i], low[(i + 1) % sides], high[(i + 1) % sides], high[i]});
        geo::Mesh top = m;
        for (geo::Index p = 0; p < top.pointCapacity(); ++p)
            top.setPosition(p, top.position(p) + glm::dvec3(0.0, 50.0, 0.0));
        const geo::Index split = m.numFaces();
        m.append(top);
        std::vector<geo::Index> upper;
        for (geo::Index f = split; f < m.faceCapacity(); ++f)
            upper.push_back(f);
        geo::pieces::assign(m, upper, 1);
        std::span<glm::vec2> uv = m.cornerAttrs().getOrAdd<glm::vec2>("uv0");
        for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        {
            const double x = double(f % split) * edge, y = f < split ? 0.0 : 50.0;
            int k = 0;
            m.forEachFaceCorner(f, [&](geo::Index c) {
                uv[c] = glm::vec2(glm::dvec2(x + (k == 1 || k == 2 ? edge : 0.0), y + (k > 1 ? 50.0 : 0.0)) * 0.003);
                ++k;
            });
        }
        for (const double height : {3.0, -3.0, 0.0})
        {
            CAPTURE(height);
            geo::pieces::SplitOptions o;
            o.capped = [](int) { return true; };
            o.profile = [&](int) { return geo::pieces::CapProfile{6.0, height}; };
            const geo::Mesh out = geo::pieces::splitJoined(m, o);
            const CapUvReport r = capUvs(out, "uv0");
            CHECK(r.islands == 2);
            CHECK(r.overlapping == 0);
            CHECK(r.onOthers == 0);
            CHECK(r.scale == doctest::Approx(0.003).epsilon(0.03));
            CHECK(r.lo.x >= 0.0f);
            CHECK(r.hi.y <= 1.0f);
            CHECK_FALSE(geo::pieces::capUvsOutside(out));
        }
    }

    // Through the stack, live and applied.
    for (const bool full : {false, true})
    {
        CAPTURE(full);
        const std::string s = uvPillar(full);
        run("splitPlane", {{"args", {s}}, {"height", 10.0}});
        run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", 8.0}, {"capHeight", 4.0}});
        run("autoBevel", {{"args", {s}}, {"offset", 1.0}});
        run("addModifier", {{"args", {s}}, {"kind", "subdivision"}, {"params", {{"levels", 1}}}});
        for (const bool applied : {false, true})
        {
            CAPTURE(applied);
            CHECK(run("pieces", pieceArgs({s}))["capUvsOutside"] == full);
            if (applied)
                run("applyAllModifiers", pieceArgs({s}));
            const geo::Mesh out = shownMesh(s);
            for (const char* set : {"uv0", "uv1"})
            {
                CAPTURE(set);
                const CapUvReport r = capUvs(out, set);
                CHECK(r.islands == 1);
                CHECK(r.overlapping == 0);
                CHECK(r.onOthers == 0);
                CHECK(r.scale == doctest::Approx(full ? 0.0025 : 0.001).epsilon(0.06));
                if (full)
                    CHECK(r.lo.x > 1.0f);
                else
                    CHECK(std::max(r.hi.x, r.hi.y) < 1.0f);
            }
        }
    }
}

namespace
{
double volume(const geo::Mesh& m)
{
    double v = 0.0;
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
        {
            const std::vector<geo::Index> p = m.facePoints(f);
            for (size_t i = 2; i < p.size(); ++i)
                v += glm::dot(m.position(p[0]), glm::cross(m.position(p[i - 1]), m.position(p[i]))) / 6.0;
        }
    return v;
}

int notQuads(const geo::Mesh& m)
{
    int out = 0;
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        out += m.faceValid(f) && m.faceSize(f) != 4;
    return out;
}
} // namespace

TEST_CASE("pieces: a cap inset from the long sides only steps the seam, and the other piece is notched to fit")
{
    for (const bool stacked : {false, true})
        for (const double height : {4.0, -4.0})
        {
            CAPTURE(stacked);
            CAPTURE(height);
            auto build = [&] {
                run("newScene");
                const std::string s = run("polyCube", {{"name", "Wall"}, {"width", 30.0}, {"height", 200.0}, {"depth", 300.0},
                                                       {"subdivisionsX", 1}, {"subdivisionsZ", 4}, {"subdivisionsY", 2}})[0];
                if (stacked)
                {
                    run("autoBevel", {{"args", {s}}, {"offset", 1.0}});
                    run("addModifier", {{"args", {s}}, {"kind", "subdivision"}, {"params", {{"levels", 1}}}});
                }
                run("splitPlane", {{"args", {s}}, {"height", 30.0}});
                run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", 5.0}, {"capHeight", height}, {"capSides", "long"}});
                run("editPiece", {{"args", {s}}, {"piece", "Top"}, {"cap", true}});
                return s;
            };
            std::string s = build();
            CHECK(run("pieces", pieceArgs({s}))["pieces"][0]["capSidesFailed"] == false);
            const geo::Mesh live = shownMesh(s);
            const geo::Mesh bottom = pieceMesh(live, 0), top = pieceMesh(live, 1);
            CHECK(closed(bottom));
            CHECK(closed(top));
            CHECK(notQuads(live) == 0);
            // The panel runs the wall's whole length (the bevels take a little off), and what it adds to one half is missing from the other.
            const double step = 20.0 * 300.0 * height;
            CHECK(volume(bottom) == doctest::Approx(30.0 * 300.0 * 130.0 + step).epsilon(0.004));
            CHECK(volume(top) == doctest::Approx(30.0 * 300.0 * 70.0 - step).epsilon(0.004));
            CHECK((height > 0 ? bottom.bounds().max.y : -top.bounds().min.y) == doctest::Approx(height > 0 ? 30.0 + height : -30.0 - height));

            const CapUvReport uv = capUvs(live, "uv0");
            CHECK(uv.islands == 2);
            CHECK(uv.overlapping == 0);

            if (!stacked)
                continue;
            for (const bool all : {true, false})
            {
                CAPTURE(all);
                s = build();
                if (all)
                    run("applyAllModifiers", pieceArgs({s}));
                else
                    for (const scene::NodeId m : scene::modifiers::stack(g(), id(s)))
                        run("applyModifier", pieceArgs({g().node(m)->path()}));
                const geo::Mesh applied = shownMesh(s);
                CHECK(applied.numFaces() == live.numFaces());
                CHECK(closed(pieceMesh(applied, 0)));
                CHECK(volume(pieceMesh(applied, 0)) == doctest::Approx(volume(bottom)).epsilon(1e-6));
            }
        }

    // A round outline has no ends to run through.
    run("newScene");
    const std::string c = run("polyCylinder", {{"name", "Post"}, {"radius", 20.0}, {"height", 100.0}, {"subdivisionsHeight", 2}})[0];
    run("splitPlane", {{"args", {c}}, {"height", 10.0}});
    run("editPiece", {{"args", {c}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", 25.0}, {"capHeight", 4.0}, {"capSides", "long"}});
    CHECK(run("pieces", pieceArgs({c}))["pieces"][0]["capSidesFailed"] == true);
    CHECK(closed(pieceMesh(shownMesh(c), 0)));
}

TEST_CASE("pieces: a cap doesn't change how the walls beside it shade, so the cut doesn't show while both pieces are")
{
    for (const double inset : {0.0, 8.0})
    {
        CAPTURE(inset);
        run("newScene");
        const std::string s = run("polyCube", {{"name", "Pillar"}, {"width", 40.0}, {"height", 300.0}, {"depth", 40.0},
                                               {"subdivisionsX", 1}, {"subdivisionsZ", 1}, {"subdivisionsY", 2}})[0];
        run("autoBevel", {{"args", {s}}, {"offset", 1.0}, {"segments", 3}});
        run("addModifier", {{"args", {s}}, {"kind", "subdivision"}, {"params", {{"levels", 2}}}});
        run("splitPlane", {{"args", {s}}, {"height", 37.0}});
        auto walls = [&](const geo::Mesh& m) {
            const std::span<const glm::vec3> n = m.cornerAttrs().get<glm::vec3>(geo::attr::kNormal);
            REQUIRE(n.size() == m.cornerCapacity());
            const std::span<const bool> cap = m.faceAttrs().get<bool>(geo::pieces::kCapLayer);
            std::map<std::array<long, 6>, glm::vec3> out;
            for (geo::Index f = 0; f < m.faceCapacity(); ++f)
                if (m.faceValid(f))
                    m.forEachFaceCorner(f, [&](geo::Index c) {
                        const glm::dvec3 p = m.position(m.cornerPoint(c)), q = m.faceCentroid(f);
                        if (std::abs(p.y - 37.0) > 1e-6)
                            return;
                        if (f < cap.size() && cap[f])
                            CHECK(n[c].y > (inset > 0.0 ? 0.5f : 0.999f));
                        else
                            out[{std::lround(p.x * 1e3), std::lround(p.y * 1e3), std::lround(p.z * 1e3), std::lround(q.x * 1e3), std::lround(q.y * 1e3),
                                 std::lround(q.z * 1e3)}] = n[c];
                    });
            return out;
        };
        const auto open = walls(shownMesh(s));
        run("editPiece", {{"args", {s}}, {"piece", "Bottom"}, {"cap", true}, {"capInset", inset}, {"capHeight", inset * 0.5}});
        const geo::Mesh capped = shownMesh(s);
        const auto closed = walls(capped);
        CHECK(open.size() == closed.size());
        for (const auto& [key, n] : open)
        {
            REQUIRE(closed.contains(key));
            CHECK(glm::length(closed.at(key) - n) < 1e-5f);
        }
        // Smooth Mesh Preview smooths the split mesh once more: the cut stays where it is, and the walls smooth over it.
        const geo::Mesh preview = *ui::smoothedFor(std::make_shared<const geo::Mesh>(capped), 2);
        const std::vector<glm::vec3> pn = geo::cornerNormals(preview);
        const std::span<const bool> pcap = preview.faceAttrs().get<bool>(geo::pieces::kCapLayer);
        int rim = 0;
        for (geo::Index f = 0; f < preview.faceCapacity(); ++f)
            if (preview.faceValid(f) && !pcap[f] && std::abs(preview.faceNormal(f).y) < 0.1)
                preview.forEachFaceCorner(f, [&](geo::Index c) {
                    const double y = preview.position(preview.cornerPoint(c)).y;
                    if (std::abs(y - 37.0) > 0.5)
                        return;
                    ++rim;
                    CHECK((std::abs(y - 37.0) < 1e-6 || std::abs(y - 37.0) > 1e-3));
                    CHECK(std::abs(pn[c].y) < 1e-3f);
                });
        CHECK(rim > 0);

        // Drawn from the stored normals, and the same if something above Pieces drops them.
        const std::span<const bool> cap = capped.faceAttrs().get<bool>(geo::pieces::kCapLayer);
        const std::span<const bool> hard = capped.edgeAttrs().get<bool>(geo::attr::kHard);
        int soft = 0;
        for (geo::Index e = 0; e < capped.edgeCapacity(); ++e)
            if (capped.edgeValid(e) && capped.isManifoldEdge(e))
            {
                const geo::Index c = capped.edgeCorner(e);
                soft += cap[capped.cornerFace(c)] != cap[capped.cornerFace(capped.cornerRadial(c))] && !hard[e];
            }
        CHECK(soft == 0);
    }
}

TEST_CASE("pieces: a duplicate stays split by the plane its source uses")
{
    run("newScene");
    const std::string a = run("polyCube", {{"height", 100.0}, {"subdivisionsY", 4}})[0];
    const std::string plane = run("splitPlane", {{"args", {a}}, {"height", 20.0}}).get<std::string>();
    const std::string b = run("duplicate", {{"args", {a}}})[0];
    auto split = [](const std::string& n) {
        const geo::Mesh m = shownMesh(n);
        const std::span<const int32_t> piece = m.faceAttrs().get<int32_t>("piece");
        std::set<int32_t> out;
        for (geo::Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f) && f < piece.size())
                out.insert(piece[f]);
        return out.size();
    };
    CHECK(split(a) == 2);
    CHECK(split(b) == 2);
}
