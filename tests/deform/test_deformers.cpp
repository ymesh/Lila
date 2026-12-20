#include <doctest/doctest.h>

#include "TestUtil.h"

#include "ops/Command.h"
#include "geo/Mesh.h"
#include "io/SceneFile.h"
#include "scene/Deformers.h"
#include "scene/Graph.h"
#include "scene/Lattice.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "scene/Morphs.h"

#include <glm/gtc/matrix_transform.hpp>
#include <ufbx.h>

#include <filesystem>

using namespace lila;
using namespace lila::scene;
using json = nlohmann::json;
using namespace deformtest;
namespace fs = std::filesystem;

TEST_CASE("morph: weights, envelope, weight map, live targets and undo")
{
    run("newScene");
    std::string base = run("polyCube", {{"name", "Base"}})[0];
    std::string smile = run("polyCube", {{"name", "Smile"}})[0];
    std::string frown = run("polyCube", {{"name", "Frown"}})[0];
    editPoints(smile, [](geo::Index p, const glm::dvec3&) { return p == 0 ? glm::dvec3(0, 10, 0) : glm::dvec3(0.0); });
    std::vector<glm::dvec3> rest = points(base);

    std::string bs = run("morph", {{"args", {smile, base}}});
    CHECK(run("deformers", {{"args", {base}}}) == json::array({bs}));
    json targets = run("morphTargets", {{"args", {bs}}});
    REQUIRE(targets.size() == 1);
    CHECK(targets[0]["name"] == "Smile");
    CHECK(targets[0]["sliderMin"] == 0.0);
    CHECK(targets[0]["sliderMax"] == 1.0);
    std::string smileTarget = targets[0]["node"];
    CHECK(samePoints(points(base), rest));
    run("setAttr", {{"args", {smileTarget + ".sliderMin", -1.0}}});
    CHECK(run("morphTargets", {{"args", {bs}}})[0]["sliderMin"] == -1.0);
    run("setAttr", {{"args", {smileTarget + ".weight", -1.0}}});
    CHECK(near(points(base)[0], rest[0] - glm::dvec3(0, 10, 0)));
    run("setAttr", {{"args", {smileTarget + ".weight", 0.0}}});

    run("setAttr", {{"args", {smileTarget + ".weight", 1.0}}});
    CHECK(near(points(base)[0], rest[0] + glm::dvec3(0, 10, 0)));
    CHECK(near(points(base)[1], rest[1]));
    run("setAttr", {{"args", {smileTarget + ".weight", 0.5}}});
    CHECK(near(points(base)[0], rest[0] + glm::dvec3(0, 5, 0)));
    run("setAttr", {{"args", {bs + ".envelope", 0.5}}});
    CHECK(near(points(base)[0], rest[0] + glm::dvec3(0, 2.5, 0)));
    run("setAttr", {{"args", {bs + ".envelope", 1.0}}});
    run("setDeformerWeights", {{"args", {bs}}, {"points", {0}}, {"value", 0.0}});
    CHECK(near(points(base)[0], rest[0]));
    CHECK(run("deformerWeights", {{"args", {bs}}})[0].get<double>() == 0.0);
    run("undo");
    CHECK(near(points(base)[0], rest[0] + glm::dvec3(0, 5, 0)));

    // A live target follows edits to its mesh.
    json added = run("addMorphTarget", {{"args", {base, frown}}, {"live", true}});
    REQUIRE(added.size() == 1);
    std::string frownTarget = added[0];
    run("setAttr", {{"args", {frownTarget + ".weight", 1.0}}});
    CHECK(near(points(base)[3], rest[3]));
    editPoints(frown, [](geo::Index p, const glm::dvec3&) { return p == 3 ? glm::dvec3(-4, 0, 0) : glm::dvec3(0.0); });
    CHECK(near(points(base)[3], rest[3] + glm::dvec3(-4, 0, 0)));

    // Extracting rebuilds the full target shape.
    std::string extracted = run("extractMorphTarget", {{"args", {smileTarget}}});
    CHECK(near(points(extracted)[0], rest[0] + glm::dvec3(0, 10, 0)));

    run("removeMorphTarget", {{"args", {frownTarget}}});
    CHECK(run("morphTargets", {{"args", {base}}}).size() == 1);
    CHECK(near(points(base)[3], rest[3]));
    run("undo");
    CHECK(run("morphTargets", {{"args", {base}}}).size() == 2);
}

TEST_CASE("morph sits under the skinCluster, and deformers save and load")
{
    run("newScene");
    std::string mesh = run("polyCylinder", {{"name", "Tube"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 4}})[0];
    std::string target = run("polyCylinder", {{"name", "Bulge"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 4}})[0];
    editPoints(target, [](geo::Index, const glm::dvec3& p) { return glm::dvec3(p.x, 0, p.z) * 0.2; });
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, -50, 0)}, {"name", "bone_a"}});
    run("joint", {{"position", v3(0, 50, 0)}, {"name", "bone_b"}});
    std::string skin = run("skinCluster", {{"args", {"bone_a", mesh}}});
    std::string bs = run("morph", {{"args", {target, mesh}}});
    json stack = run("modifiers", {{"args", {mesh}}});
    REQUIRE(stack.size() == 2);
    CHECK(stack[0] == bs);
    CHECK(stack[1] == skin);
    std::string t = run("morphTargets", {{"args", {bs}}})[0]["node"];
    run("setAttr", {{"args", {t + ".weight", 0.75}}});
    std::vector<glm::dvec3> before = points(mesh);

    std::string handle = run("nonlinear", {{"args", {mesh}}, {"type", "twist"}})[0];
    std::vector<glm::dvec3> twisted = points(mesh);
    CHECK_FALSE(samePoints(twisted, before));

    for (const char* ext : {".lila", ".lilaa"})
    {
        std::string path = tempFile(std::string("deformers") + ext).string();
        run("saveScene", {{"args", {path}}});
        run("newScene");
        run("openScene", {{"args", {path}}});
        CHECK(samePoints(points(mesh), twisted, 1e-4));
        CHECK(run("morphTargets", {{"args", {bs}}})[0]["weight"].get<double>() == doctest::Approx(0.75));
        CHECK(run("deformers", {{"args", {mesh}}}).size() == 2);
    }
    (void)handle;
}

TEST_CASE("nonlinear: rest is untouched, the handle drives it, falloff and envelope limit it")
{
    run("newScene");
    std::string mesh = run("polyCube", {{"name", "Pole"}, {"width", 10}, {"height", 100}, {"depth", 10}, {"subdivisionsY", 10}})[0];
    std::vector<glm::dvec3> rest = points(mesh);
    json made = run("nonlinear", {{"args", {mesh}}, {"type", "bend"}, {"params", {{"angle", 0.0}}}});
    REQUIRE(made.size() == 2);
    std::string handle = made[0], bend = made[1];
    CHECK(samePoints(points(mesh), rest));
    run("setAttr", {{"args", {bend + ".angle", 90.0}}});
    std::vector<glm::dvec3> bent = points(mesh);
    CHECK_FALSE(samePoints(bent, rest));
    // The bottom stays (low bound -1 is the bottom, bend is centred), the top curls toward +x.
    double topX = -1e9;
    for (const auto& p : bent)
        topX = std::max(topX, p.x);
    CHECK(topX > 10.0);

    run("setAttr", {{"args", {bend + ".envelope", 0.0}}});
    CHECK(samePoints(points(mesh), rest));
    run("setAttr", {{"args", {bend + ".envelope", 1.0}}});

    // A falloff radius well inside the mesh leaves the far ends alone.
    run("setAttr", {{"args", {bend + ".falloffRadius", 0.3}}});
    std::vector<glm::dvec3> limited = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
        if (std::abs(rest[i].y) > 20.0)
            CHECK(near(limited[i], rest[i]));
    run("setAttr", {{"args", {bend + ".falloffRadius", 0.0}}});

    // Every kind evaluates and changes the mesh.
    for (const char* kind : {"twist", "taper", "squash", "sine", "wave"})
    {
        run("newScene");
        std::string m = run("polyCube", {{"name", "Box"}, {"width", 20}, {"height", 100}, {"depth", 20}, {"subdivisionsX", 6},
                                         {"subdivisionsY", 10}, {"subdivisionsZ", 6}})[0];
        std::vector<glm::dvec3> r = points(m);
        json res = run("nonlinear", {{"args", {m}}, {"type", kind}});
        CAPTURE(kind);
        CHECK_FALSE(samePoints(points(m), r));
        // Rotating the handle changes the result: the deformation lives in handle space.
        std::vector<glm::dvec3> a = points(m);
        run("setAttr", {{"args", {res[0].get<std::string>() + ".rotateZ", 30.0}}});
        CHECK_FALSE(samePoints(points(m), a));
    }
}

TEST_CASE("lattice: identity at rest, moving a lattice point or the lattice moves the mesh")
{
    run("newScene");
    std::string mesh = run("polySphere", {{"name", "Ball"}, {"radius", 10}})[0];
    std::vector<glm::dvec3> rest = points(mesh);
    for (const char* interp : {"trilinear", "bernstein", "bspline"})
    {
        run("newScene");
        mesh = run("polySphere", {{"name", "Ball"}, {"radius", 10}})[0];
        json made = run("lattice", {{"args", {mesh}}, {"divisions", v3(3, 3, 3)}, {"interpolation", interp}});
        REQUIRE(made.size() == 2);
        std::string lat = made[0];
        CAPTURE(interp);
        CHECK(samePoints(points(mesh), rest, 1e-6));
        // Raise the top layer of lattice points: the top of the ball rises, the bottom stays.
        editPoints(lat, [](geo::Index, const glm::dvec3& p) { return p.y > 0.4 ? glm::dvec3(0, 0.5, 0) : glm::dvec3(0.0); });
        std::vector<glm::dvec3> out = points(mesh);
        size_t top = 0, bottom = 0;
        for (size_t i = 0; i < rest.size(); ++i)
        {
            if (rest[i].y > rest[top].y)
                top = i;
            if (rest[i].y < rest[bottom].y)
                bottom = i;
        }
        CHECK(out[top].y > rest[top].y + 1.0);
        CHECK(std::abs(out[bottom].y - rest[bottom].y) < 1.0);
    }
    // Moving the whole lattice carries the mesh inside it.
    run("newScene");
    mesh = run("polySphere", {{"name", "Ball"}, {"radius", 10}})[0];
    std::string lat = run("lattice", {{"args", {mesh}}})[0];
    run("move", {{"args", {lat}}, {"by", v3(0, 5, 0)}});
    std::vector<glm::dvec3> moved = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
        CHECK(near(moved[i], rest[i] + glm::dvec3(0, 5, 0), 1e-6));
}

TEST_CASE("lattice: divisions default to 1, change later and keep the shape")
{
    run("newScene");
    const std::string mesh = run("polySphere", {{"name", "Ball"}, {"radius", 10}})[0];
    const std::string lat = run("lattice", {{"args", {mesh}}})[0];
    Graph& g = Graph::current();
    const NodeId id = g.find(lat)->id();
    auto cage = [&] { return modifiers::cage(g, id); };
    auto set = [&](const char* attr, int n) { run("setAttr", {{"args", {lat + attr, n}}}); };
    CHECK(cage()->numPoints() == 8);

    editPoints(lat, [](geo::Index, const glm::dvec3& p) { return p.y > 0 ? glm::dvec3(0.2, 0.5, 0) : glm::dvec3(0.0); });
    const std::vector<glm::dvec3> shaped = points(mesh);
    set(".divisionsX", 3);
    set(".divisionsY", 2);
    CHECK(cage()->numPoints() == 4 * 3 * 2);
    CHECK(samePoints(points(mesh), shaped, 1e-6));

    // An edit lands on the new points.
    editPoints(lat, [](geo::Index p, const glm::dvec3&) { return p == 23 ? glm::dvec3(0, 1, 0) : glm::dvec3(0.0); });
    CHECK(cage()->numPoints() == 24);
    const std::vector<glm::dvec3> edited = points(mesh);
    CHECK_FALSE(samePoints(edited, shaped, 1e-3));

    // Fewer and back again loses nothing while no point is edited.
    set(".divisionsX", 1);
    CHECK(cage()->numPoints() == 12);
    set(".divisionsX", 3);
    CHECK(samePoints(points(mesh), edited, 1e-9));

    const fs::path file = fs::temp_directory_path() / "lila_lattice_divisions.lila";
    set(".divisionsZ", 4);
    const std::vector<glm::dvec3> saved = points(mesh);
    run("saveScene", {{"args", {file.string()}}});
    run("openScene", {{"args", {file.string()}}, {"force", true}});
    CHECK(Graph::current().find(lat)->as<int64_t>(LatticeNode::kDivisionsZ) == 4);
    CHECK(samePoints(points(mesh), saved, 1e-6));
    fs::remove(file);
}

TEST_CASE("lattice: one from before lattices had divisions takes them from its points")
{
    run("newScene");
    const std::string mesh = run("polyCube", {{"name", "Box"}})[0];
    const std::string lat = run("lattice", {{"args", {mesh}}, {"divisions", v3(3, 2, 4)}})[0];
    json doc = io::serialize();
    size_t stripped = 0;
    for (json& n : doc["nodes"])
        if (n["type"] == "lattice")
            for (const char* a : {"divisionsX", "divisionsY", "divisionsZ", "divisionsFromPoints"})
                stripped += n["attrs"].erase(a);
    REQUIRE(stripped == 4);
    io::deserialize(doc);
    CHECK((lattice::pointsPerAxis(*Graph::current().find(lat)) == glm::ivec3(4, 3, 5)));

    std::string name = "lattice";
    CHECK(ops::upgradeCall(name, {{"divisions", {2, 5, 3}}}, 1)["divisions"] == json::array({1, 4, 2}));
    CHECK(ops::upgradeCall(name, json::object(), 1)["divisions"] == json::array({3, 3, 3}));
}

TEST_CASE("controlledBy: a handle's deformers, grouped over the meshes it deforms")
{
    run("newScene");
    const std::string a = run("polyCube", {{"name", "A"}})[0], b = run("polyCube", {{"name", "B"}})[0];
    const json bend = run("nonlinear", {{"args", {a, b}}, {"type", "bend"}});
    REQUIRE(bend.size() == 3);
    Graph& g = Graph::current();
    auto of = [&](const std::string& n) { return deformers::controlledBy(g, g.find(n)->id()); };
    REQUIRE(of(bend[0]).size() == 1);
    CHECK(of(bend[0])[0].size() == 2);
    CHECK(of(a).empty());
    const json lat = run("lattice", {{"args", {a}}});
    REQUIRE(of(lat[0]).size() == 1);
    CHECK(g.node(of(lat[0])[0][0])->name() == lat[1].get<std::string>());
}

TEST_CASE("wrap and cage follow their driver")
{
    for (const char* cmd : {"wrap", "cage"})
    {
        CAPTURE(cmd);
        run("newScene");
        std::string mesh = run("polySphere", {{"name", "Ball"}, {"radius", 10}})[0];
        std::string driver = run("polyCube", {{"name", "Proxy"}, {"width", 30}, {"height", 30}, {"depth", 30}})[0];
        std::vector<glm::dvec3> rest = points(mesh);
        json made = run(cmd, {{"args", {mesh, driver}}});
        REQUIRE(made.size() == 1);
        CHECK(samePoints(points(mesh), rest, 1e-6));
        run("move", {{"args", {driver}}, {"by", v3(3, 0, -2)}});
        std::vector<glm::dvec3> moved = points(mesh);
        for (size_t i = 0; i < rest.size(); ++i)
            CHECK(near(moved[i], rest[i] + glm::dvec3(3, 0, -2), 1e-6));
        // Pulling one side of the driver pulls that side of the mesh most.
        run("move", {{"args", {driver}}, {"by", v3(-3, 0, 2)}});
        editPoints(driver, [](geo::Index, const glm::dvec3& p) { return p.x > 0 ? glm::dvec3(6, 0, 0) : glm::dvec3(0.0); });
        std::vector<glm::dvec3> pulled = points(mesh);
        size_t right = 0, left = 0;
        for (size_t i = 0; i < rest.size(); ++i)
        {
            if (rest[i].x > rest[right].x)
                right = i;
            if (rest[i].x < rest[left].x)
                left = i;
        }
        CHECK(pulled[right].x - rest[right].x > pulled[left].x - rest[left].x + 1.0);
        for (const char* ext : {".lila", ".lilaa"})
        {
            std::string path = tempFile(std::string(cmd) + ext).string();
            run("saveScene", {{"args", {path}}});
            run("newScene");
            run("openScene", {{"args", {path}}});
            CHECK(samePoints(points(mesh), pulled, 1e-4));
        }
        // Rebinding makes the current state the rest.
        run("rebindDeformer", {{"args", {made[0]}}});
        CHECK(samePoints(points(mesh), rest, 1e-6));
    }
}

TEST_CASE("deltaMush keeps rest detail and smooths a bend")
{
    run("newScene");
    std::string mesh = run("polyCylinder", {{"name", "Arm"}, {"radius", 5}, {"height", 100}, {"subdivisionsHeight", 20}})[0];
    std::vector<glm::dvec3> rest = points(mesh);
    json made = run("nonlinear", {{"args", {mesh}}, {"type", "bend"}, {"params", {{"angle", 120.0}, {"lowBound", 0.0}, {"highBound", 0.2}}}});
    std::vector<glm::dvec3> bent = points(mesh);
    std::string mush = run("deltaMush", {{"args", {mesh}}})[0];
    // Bound above the bend, the rest shape is the bent one, so it changes nothing.
    CHECK(samePoints(points(mesh), bent, 1e-6));
    // Bound at rest, it corrects the bend: the output differs from the raw bend but stays finite.
    run("setAttr", {{"args", {made[1].get<std::string>() + ".angle", 0.0}}});
    run("rebindDeformer", {{"args", {mush}}});
    CHECK(samePoints(points(mesh), rest, 1e-6));
    run("setAttr", {{"args", {made[1].get<std::string>() + ".angle", 120.0}}});
    std::vector<glm::dvec3> mushed = points(mesh);
    CHECK_FALSE(samePoints(mushed, bent, 1e-3));
    for (const auto& p : mushed)
        CHECK(std::isfinite(p.x + p.y + p.z));
    std::string path = tempFile("mush.lila").string();
    run("saveScene", {{"args", {path}}});
    run("newScene");
    run("openScene", {{"args", {path}}});
    CHECK(samePoints(points(mesh), mushed, 1e-6));
}

TEST_CASE("softMod moves points near the handle and leaves far ones")
{
    run("newScene");
    std::string mesh = run("polyPlane", {{"name", "Sheet"}, {"width", 100}, {"depth", 100}, {"subdivisionsX", 10}, {"subdivisionsZ", 10}})[0];
    std::vector<glm::dvec3> rest = points(mesh);
    json made = run("softMod", {{"args", {mesh}}, {"position", v3(0, 0, 0)}, {"radius", 30.0}});
    REQUIRE(made.size() == 2);
    CHECK(samePoints(points(mesh), rest));
    run("move", {{"args", {made[0]}}, {"by", v3(0, 10, 0)}});
    std::vector<glm::dvec3> out = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
    {
        double d = glm::length(rest[i]);
        if (d < 1e-6)
            CHECK(out[i].y == doctest::Approx(10.0));
        else if (d > 30.0)
            CHECK(near(out[i], rest[i]));
        else
            CHECK(out[i].y <= 10.0 + 1e-9);
    }
    // Radius 0 is a cluster: everything moves.
    run("setAttr", {{"args", {made[1].get<std::string>() + ".falloffRadius", 0.0}}});
    out = points(mesh);
    for (size_t i = 0; i < rest.size(); ++i)
        CHECK(near(out[i], rest[i] + glm::dvec3(0, 10, 0)));
}

TEST_CASE("morph targets export to FBX with weight curves and import back")
{
    run("newScene");
    std::string mesh = run("polyCylinder", {{"name", "Tube"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 4}})[0];
    std::string target = run("polyCylinder", {{"name", "Bulge"}, {"radius", 10}, {"height", 100}, {"subdivisionsHeight", 4}})[0];
    editPoints(target, [](geo::Index, const glm::dvec3& p) { return glm::dvec3(p.x, 0, p.z) * 0.5; });
    std::vector<glm::dvec3> rest = points(mesh), full = points(target);
    run("select", {{"args", json::array()}});
    run("joint", {{"position", v3(0, -50, 0)}, {"name", "bone_a"}});
    run("joint", {{"position", v3(0, 50, 0)}, {"name", "bone_b"}});
    run("skinCluster", {{"args", {"bone_a", mesh}}});
    std::string bs = run("morph", {{"args", {target, mesh}}});
    std::string t = run("morphTargets", {{"args", {bs}}})[0]["node"];
    run("setKeyframe", {{"args", {t + ".weight"}}, {"time", 0.0}, {"value", 0.0}});
    run("setKeyframe", {{"args", {t + ".weight"}}, {"time", 1.0}, {"value", 1.0}});
    run("currentTime", {{"args", {0.5}}});

    std::string path = tempFile("morphs.fbx").string();
    run("exportFbx", {{"args", {path, mesh, "bone_a"}}, {"kind", "skeletal"}, {"start", 0}, {"end", 30}, {"profile", "generic"},
                      {"triangulate", "off"}, {"tangents", false}});

    ufbx_load_opts opts{};
    ufbx_error err{};
    ufbx_scene* fbx = ufbx_load_file(path.c_str(), &opts, &err);
    REQUIRE(fbx);
    REQUIRE(fbx->blend_deformers.count == 1);
    const ufbx_blend_deformer* bd = fbx->blend_deformers.data[0];
    REQUIRE(bd->channels.count == 1);
    const ufbx_blend_channel* ch = bd->channels.data[0];
    CHECK(std::string(ch->name.data, ch->name.length) == "Bulge");
    REQUIRE(ch->target_shape);
    CHECK(ch->target_shape->num_offsets > 0);
    double maxOffset = 0.0;
    for (size_t k = 0; k < ch->target_shape->num_offsets; ++k)
    {
        ufbx_vec3 o = ch->target_shape->position_offsets.data[k];
        maxOffset = std::max(maxOffset, std::sqrt(o.x * o.x + o.y * o.y + o.z * o.z));
    }
    CHECK(maxOffset == doctest::Approx(5.0).epsilon(1e-3));
    // The mesh goes out neutral (weight 0), whatever the current weight is.
    const ufbx_mesh* um = nullptr;
    for (size_t i = 0; i < fbx->meshes.count; ++i)
        um = fbx->meshes.data[i];
    REQUIRE(um);
    double maxRadius = 0.0;
    for (size_t v = 0; v < um->vertices.count; ++v)
        maxRadius = std::max(maxRadius, std::hypot(um->vertices.data[v].x, um->vertices.data[v].z));
    CHECK(maxRadius == doctest::Approx(10.0).epsilon(1e-3));
    REQUIRE(fbx->anim_layers.count >= 1);
    CHECK(ufbx_find_anim_prop(fbx->anim_layers.data[0], &ch->element, "DeformPercent") != nullptr);
    ufbx_free_scene(fbx);

    // Importing brings the morph back as a morph target.
    run("newScene");
    run("importFbx", {{"args", {path}}});
    json imported = run("morphTargets", {{"args", {"Tube"}}});
    REQUIRE(imported.size() == 1);
    CHECK(imported[0]["name"] == "Bulge");
    std::string node = imported[0]["node"];
    run("setAttr", {{"args", {node + ".weight", 1.0}}});
    std::string ibs = run("deformers", {{"args", {"Tube"}}})[0];
    graph().evaluate();
    std::vector<morphs::Target> got = morphs::targets(graph(), graph().find(ibs)->id());
    REQUIRE(got.size() == 1);
    double maxDelta = 0.0;
    for (const glm::dvec3& d : got[0].deltas)
        maxDelta = std::max(maxDelta, glm::length(d));
    CHECK(maxDelta == doctest::Approx(5.0).epsilon(1e-3));
    (void)rest;
    (void)full;
}
