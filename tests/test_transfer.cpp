#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "geo/Mesh.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"

#include <algorithm>

using namespace lila;
using json = nlohmann::json;
using namespace testutil;

TEST_CASE("transfer attributes copies uvs and positions")
{
    run("newScene");
    std::string src = run("polySphere", {{"radius", 50.0}, {"name", "Src"}, {"generator", false}})[0];
    std::string dst = run("polySphere", {{"radius", 50.0}, {"name", "Dst"}, {"generator", false}, {"subdivisionsAxis", 40}, {"subdivisionsHeight", 30}})[0];
    run("transferAttributes", {{"args", {src, dst}}, {"uvs", true}});
    const geo::Mesh& d = meshOf(dst);
    auto uv = d.cornerAttrs().get<glm::vec2>("uv0");
    REQUIRE(!uv.empty());
    // A point on the equator of the denser sphere should land on the source's uv band there, v near 0.5.
    size_t near = 0;
    for (geo::Index c = 0; c < d.cornerCapacity(); ++c)
        if (d.cornerValid(c) && std::abs(d.position(d.cornerPoint(c)).y) < 1e-6)
            near += std::abs(uv[c].y - 0.5f) < 0.05f;
    CHECK(near > 0);

    // Shrink-wrap: a big cube pulled onto the sphere ends inside the sphere's bounds.
    std::string box = run("polyCube", {{"name", "Box"}, {"generator", false}, {"width", 300}, {"height", 300}, {"depth", 300},
                                       {"subdivisionsX", 4}, {"subdivisionsZ", 4}, {"subdivisionsZ", 4}})[0];
    run("transferAttributes", {{"args", {src, box}}, {"uvs", false}, {"positions", true}});
    json info = run("meshInfo", {{"args", {box}}});
    CHECK(info["boundsMax"][0].get<double>() <= 50.0 + 1e-6);
    run("undo");
    CHECK(run("meshInfo", {{"args", {box}}})["boundsMax"][0].get<double>() == doctest::Approx(150));
}

TEST_CASE("transfer attributes keeps faces off the far side of a uv seam")
{
    run("newScene");
    std::string src = run("polySphere", {{"radius", 50.0}, {"name", "Src"}, {"generator", false}})[0];
    std::string dst = run("polySphere", {{"radius", 50.0}, {"name", "Dst"}, {"generator", false}})[0];
    // Half a segment round, so every target point sits between the source's and faces straddle its seam.
    run("setAttr", {{"args", {dst + ".rotateY", 9.0}}});
    run("transferAttributes", {{"args", {src, dst}}});
    const geo::Mesh& d = meshOf(dst);
    auto uv = d.cornerAttrs().get<glm::vec2>("uv0");
    REQUIRE(!uv.empty());
    float widest = 0.0f;
    for (geo::Index f = 0; f < d.faceCapacity(); ++f)
    {
        if (!d.faceValid(f))
            continue;
        float lo = 2.0f, hi = -2.0f;
        d.forEachFaceCorner(f, [&](geo::Index c) {
            lo = std::min(lo, uv[c].x);
            hi = std::max(hi, uv[c].x);
        });
        widest = std::max(widest, hi - lo);
    }
    CHECK(widest < 0.2f);

    // Corners sampled one by one are welded again: the target splits along the source's seams, not along every edge.
    auto splitEdges = [](const geo::Mesh& m) {
        auto t = m.cornerAttrs().get<glm::vec2>("uv0");
        size_t split = 0;
        for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
        {
            if (!m.edgeValid(e))
                continue;
            geo::Index c = m.edgeCorner(e), r = m.cornerRadial(c);
            if (r == c)
                continue;
            bool aligned = m.cornerPoint(r) == m.cornerPoint(c);
            geo::Index r0 = aligned ? r : m.cornerNext(r), r1 = aligned ? m.cornerNext(r) : r;
            split += t[c] != t[r0] || t[m.cornerNext(c)] != t[r1];
        }
        return split;
    };
    CHECK(splitEdges(d) <= splitEdges(meshOf(src)) + 4);
}

TEST_CASE("transfer attributes onto chosen faces leaves the rest")
{
    run("newScene");
    std::string src = run("polyPlane", {{"name", "Src"}, {"generator", false}, {"subdivisionsX", 4}, {"subdivisionsZ", 4}})[0];
    std::string dst = run("polyPlane", {{"name", "Dst"}, {"generator", false}, {"subdivisionsX", 4}, {"subdivisionsZ", 4}})[0];
    // A quarter turn, so the uvs sampled in world space differ from the target's own.
    run("setAttr", {{"args", {src + ".rotateY", 90.0}}});
    auto before = meshOf(dst).cornerAttrs().get<glm::vec2>("uv0");
    std::vector<glm::vec2> old(before.begin(), before.end());
    run("transferAttributes", {{"args", {src, dst}}, {"faces", {0, 1}}});
    const geo::Mesh& d = meshOf(dst);
    auto uv = d.cornerAttrs().get<glm::vec2>("uv0");
    size_t changed = 0, kept = 0, others = 0;
    for (geo::Index f = 0; f < d.faceCapacity(); ++f)
        if (d.faceValid(f))
            d.forEachFaceCorner(f, [&](geo::Index c) {
                if (f <= 1)
                    changed += glm::distance(uv[c], old[c]) > 1e-4f;
                else
                {
                    ++others;
                    kept += uv[c] == old[c];
                }
            });
    CHECK(changed > 0);
    CHECK(kept == others);
}

TEST_CASE("transfer attributes onto several frozen copies elsewhere keeps the source's layout")
{
    for (const char* space : {"object", "world"})
        for (bool reordered : {false, true})
        {
            CAPTURE(space);
            CAPTURE(reordered);
            run("newScene");
            std::string src = run("polyCylinder", {{"name", "Bolt"}, {"generator", false}, {"radius", 2.0}, {"height", 20.0},
                                                   {"subdivisionsAxis", 6}, {"subdivisionsHeight", 4}})[0];
            json args = {src};
            for (int i = 0; i < 2; ++i)
            {
                std::string dst = run("duplicate", {{"args", {src}}})[0];
                run("move", {{"args", {dst}}, {"by", {40.0 - 70.0 * i, 10, 5}}});
                run("rotate", {{"args", {dst}}, {"by", {20, 50, 80 - 100 * i}}});
                run("freezeTransforms", {{"args", {dst}}});
                if (reordered)
                {
                    // The same faces stored backwards, with no uvs.
                    const geo::Mesh m = meshOf(dst);
                    std::vector<glm::dvec3> points;
                    std::vector<geo::Index> sizes, corners;
                    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
                        points.push_back(m.position(p));
                    for (geo::Index f = m.faceCapacity(); f-- > 0;)
                    {
                        sizes.push_back(m.faceSize(f));
                        m.forEachFaceCorner(f, [&](geo::Index c) { corners.push_back(m.cornerPoint(c)); });
                    }
                    scene::Graph& g = scene::Graph::current();
                    g.setValue(scene::modifiers::editPlug(g, g.find(dst)->id()),
                               scene::MeshPtr(std::make_shared<geo::Mesh>(geo::Mesh::fromPolygons(points, sizes, corners))));
                    g.evaluate();
                }
                args.push_back(dst);
            }
            run("transferAttributes", {{"args", args}, {"sampleSpace", space}});

            // Face uv areas, sorted: the same layout whichever way a symmetric copy was turned to fit.
            auto areas = [](const geo::Mesh& m) {
                auto uv = m.cornerAttrs().get<glm::vec2>("uv0");
                std::vector<double> out;
                for (geo::Index f = 0; f < m.faceCapacity() && !uv.empty(); ++f)
                {
                    double area = 0.0;
                    m.forEachFaceCorner(f, [&](geo::Index c) {
                        const glm::dvec2 a(uv[c]), b(uv[m.cornerNext(c)]);
                        area += 0.5 * (a.x * b.y - b.x * a.y);
                    });
                    out.push_back(area);
                }
                std::ranges::sort(out);
                return out;
            };
            const std::vector<double> want = areas(meshOf(src));
            REQUIRE(!want.empty());
            for (int i = 1; i < 3; ++i)
            {
                const std::vector<double> got = areas(meshOf(args[i]));
                REQUIRE(got.size() == want.size());
                for (size_t f = 0; f < want.size(); ++f)
                    CHECK(got[f] == doctest::Approx(want[f]).epsilon(0.02));
            }
        }
}

TEST_CASE("copying from one mesh to others takes selected groups as the meshes under them")
{
    run("newScene");
    auto cube = [](const char* name, double size) -> std::string {
        return run("polyCube", {{"name", name}, {"generator", false}, {"width", size}, {"height", size}, {"depth", size}})[0];
    };
    auto width = [](const std::string& name) { return run("meshInfo", {{"args", {name}}})["boundsMax"][0].get<double>() * 2.0; };
    std::string a = cube("A", 10), b = cube("B", 20), c = cube("C", 30), src = cube("Src", 40);
    std::string inner = run("group", {{"args", {b, c}}, {"name", "Inner"}});
    std::string outer = run("group", {{"args", {a, inner, src}}, {"name", "Outer"}});
    std::string empty = run("createNode", {{"args", {"transform"}}, {"name", "Empty"}});
    const json call = {{"uvs", false}, {"positions", true}, {"sampleSpace", "component"}};

    // The groups come first, but the source is the first mesh selected.
    run("select", {{"args", {outer, inner, empty, src, a}}});
    run("transferAttributes", call);
    for (const std::string& n : {a, b, c, src})
        CHECK(width(n) == doctest::Approx(40.0));
    run("undo");
    CHECK(width(b) == doctest::Approx(20.0));

    // A named group is a target too.
    json named = call;
    named["args"] = {src, inner};
    run("transferAttributes", named);
    CHECK(width(a) == doctest::Approx(10.0));
    CHECK(width(c) == doctest::Approx(40.0));

    // Only a group: nothing says which mesh is the source.
    run("select", {{"args", {outer}}});
    CHECK_THROWS_AS(run("transferAttributes", call), CommandError);
}

TEST_CASE("boolean difference cuts a closed hole")
{
    run("newScene");
    std::string box = run("polyCube", {{"width", 100.0}, {"height", 100.0}, {"depth", 100.0}, {"name", "Block"}, {"generator", false}})[0];
    std::string cutter = run("polyCylinder", {{"name", "Drill"}, {"generator", false}, {"radius", 20}, {"height", 300}})[0];
    run("polyBoolean", {{"args", {box, cutter}}, {"operation", "difference"}});
    CHECK(!run("objExists", {{"args", {cutter}}}).get<bool>());
    const geo::Mesh& m = meshOf(box);
    CHECK(m.validate(geo::kValidateManifold).empty());
    CHECK(m.numFaces() > 6);
    // The cube's flat top survives as one polygon with a hole-bordering ring of faces, not hundreds of triangles.
    CHECK(m.numFaces() < 200);
    run("undo");
    CHECK(run("objExists", {{"args", {cutter}}}).get<bool>());
}

TEST_CASE("guided transfer fits a similar piece and rebuilds its uv islands")
{
    run("newScene");
    std::string src = run("polyCube", {{"name", "Plank"}, {"generator", false}, {"width", 100}, {"height", 10}, {"depth", 20}})[0];
    std::string dst = run("polyCube", {{"name", "Plank2"}, {"generator", false}, {"width", 120}, {"height", 9}, {"depth", 22},
                                       {"subdivisionsX", 6}, {"subdivisionsY", 2}, {"subdivisionsZ", 3}})[0];
    run("rotate", {{"args", {dst}}, {"by", {0, 90, 0}}});
    run("move", {{"args", {dst}}, {"by", {400, 50, 0}}});
    json r = run("transferAttributes", {{"args", {src, dst}}, {"uvs", true}, {"sampleSpace", "guided"}});
    REQUIRE(r.is_array());
    CHECK(r[0]["fitError"].get<double>() < 0.02);
    CHECK(r[0]["islands"].get<int>() > 0);

    const geo::Mesh& s = meshOf(src);
    const geo::Mesh& d = meshOf(dst);
    auto su = s.cornerAttrs().get<glm::vec2>("uv0");
    auto du = d.cornerAttrs().get<glm::vec2>("uv0");
    REQUIRE(!du.empty());
    glm::vec2 lo(1e9f), hi(-1e9f);
    for (geo::Index c = 0; c < s.cornerCapacity(); ++c)
        if (s.cornerValid(c))
        {
            lo = glm::min(lo, su[c]);
            hi = glm::max(hi, su[c]);
        }
    const glm::vec2 pad = (hi - lo) * 0.1f;
    size_t outside = 0;
    for (geo::Index c = 0; c < d.cornerCapacity(); ++c)
        if (d.cornerValid(c))
            outside += glm::any(glm::lessThan(du[c], lo - pad)) || glm::any(glm::greaterThan(du[c], hi + pad));
    CHECK(outside == 0);

    run("undo");
    json kept = run("transferAttributes", {{"args", {src, dst}}, {"uvs", true}, {"sampleSpace", "guided"}, {"keepShape", true}});
    REQUIRE(kept.is_array());
    CHECK(kept[0]["relaxed"].get<int>() == 0);
    CHECK(kept[0]["islands"].get<int>() > 0);
}

TEST_CASE("guided transfer follows a mirrored and stretched copy")
{
    run("newScene");
    std::string src = run("polyCube", {{"name", "Bar"}, {"generator", false}, {"width", 100}, {"height", 8}, {"depth", 12},
                                       {"subdivisionsX", 6}, {"subdivisionsY", 1}, {"subdivisionsZ", 2}})[0];
    run("move", {{"args", {src}}, {"by", {60, 0, 0}}});
    run("freezeTransforms", {{"args", {src}}});
    std::string dst = run("duplicate", {{"args", {src}}})[0];
    run("scale", {{"args", {dst}}, {"by", {-1.1, 1, 0.95}}});
    run("freezeTransforms", {{"args", {dst}}});
    run("move", {{"args", {dst}}, {"by", {0, 0, 200}}});
    for (bool keep : {false, true})
    {
        json r = run("transferAttributes", {{"args", {src, dst}}, {"uvs", true}, {"sampleSpace", "guided"}, {"keepShape", keep}});
        REQUIRE(r.is_array());
        CHECK(r[0]["fitError"].get<double>() < 0.02);
        CHECK(r[0]["unwrapped"].get<int>() == 0);
        run("undo");
    }
}

TEST_CASE("guided transfer gives faces the source lacks islands of their own")
{
    run("newScene");
    std::string src = run("polyCube", {{"name", "Open"}, {"generator", false}, {"width", 100}, {"height", 10}, {"depth", 10},
                                       {"subdivisionsX", 6}})[0];
    json cap = json::array();
    const geo::Mesh& m = meshOf(src);
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f) && m.faceNormal(f).x > 0.9)
            cap.push_back(f);
    REQUIRE(!cap.empty());
    run("selectComponents", {{"args", {src}}, {"faces", cap}});
    run("deleteComponents");
    std::string dst = run("polyCube", {{"name", "Closed"}, {"generator", false}, {"width", 100}, {"height", 10}, {"depth", 10},
                                       {"subdivisionsX", 6}})[0];
    run("move", {{"args", {dst}}, {"by", {0, 0, 100}}});
    for (bool separate : {true, false})
    {
        json r = run("transferAttributes", {{"args", {src, dst}}, {"uvs", true}, {"sampleSpace", "guided"}, {"separateUnmatched", separate}});
        REQUIRE(r.is_array());
        CHECK(r[0]["unmatched"].get<int>() == (separate ? 1 : 0));
        run("undo");
    }
}
