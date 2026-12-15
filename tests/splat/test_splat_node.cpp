#include "SynthScene.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "splat/SplatCollision.h"

#include <doctest/doctest.h>
#include <glm/gtc/matrix_transform.hpp>

#include <filesystem>

using namespace lila;
using namespace lila::splat;
namespace fs = std::filesystem;

namespace
{
/**
 * The house as a trainer would write it: metres, Y down and Z forward, tilted 8 degrees and turned 20 so the import has
 * something to level, and well off the origin.
 */
fs::path writeCapture()
{
    SplatSet s = splattest::house();
    const glm::mat4 tilt = glm::rotate(glm::mat4(1.0f), glm::radians(8.0f), glm::vec3(1, 0, 0)) *
                           glm::rotate(glm::mat4(1.0f), glm::radians(20.0f), glm::vec3(0, 1, 0));
    // Y up to Y down is half a turn about X.
    const glm::mat4 toFile = glm::rotate(glm::mat4(1.0f), glm::pi<float>(), glm::vec3(1, 0, 0)) * tilt;
    const glm::quat r = glm::quat_cast(glm::mat3(toFile));
    for (size_t i = 0; i < s.size(); ++i)
    {
        s.position[i] = (glm::vec3(toFile * glm::vec4(s.position[i], 1.0f)) + glm::vec3(900.0f, 40.0f, -700.0f)) / 100.0f;
        s.scale[i] /= 100.0f;
        s.rotation[i] = glm::normalize(r * s.rotation[i]);
    }
    const fs::path dir = fs::temp_directory_path() / "lila_splat_tests";
    fs::create_directories(dir);
    const fs::path p = dir / "house_capture.ply";
    writePly(p, s);
    return p;
}

void reset()
{
    ops::execute("newScene", json::object());
}
} // namespace

TEST_CASE("splat node: import levels the capture, squares its walls and puts the floor at 0")
{
    reset();
    const fs::path file = writeCapture();
    const json r = ops::execute("importGaussianSplat", {{"args", {file.generic_string()}}});
    MESSAGE(r.dump());
    REQUIRE(r["splats"].get<size_t>() > 10000);
    scene::Graph& g = scene::Graph::current();
    scene::Node* n = g.find(r["node"].get<std::string>());
    REQUIRE(n);
    const WorldSplats w = worldSplats(g, *n);
    // Flat splats face along the axes once levelled (all but the round bush's).
    size_t flat = 0, square = 0;
    for (size_t i = 0; i < w.normal.size(); ++i)
    {
        if (w.flatness[i] > 0.3f)
            continue;
        ++flat;
        const glm::vec3 a = glm::abs(w.normal[i]);
        if (std::max({a.x, a.y, a.z}) > std::cos(glm::radians(1.0f)))
            ++square;
    }
    CHECK(double(square) / double(flat) > 0.95);
    // The street is the lowest floor: at 0. The house floor 15 cm above it.
    double lowest = 1e9;
    for (const glm::dvec3& p : w.position)
        lowest = std::min(lowest, p.y);
    CHECK(std::abs(lowest) < 1.0);
}

TEST_CASE("splat node: a .ply of splats through importPly becomes a splat")
{
    reset();
    const fs::path file = writeCapture();
    const json r = ops::execute("importPly", {{"args", {file.generic_string()}}});
    REQUIRE(r.contains("node"));
    scene::Node* n = scene::Graph::current().find(r["node"].get<std::string>());
    REQUIRE(n);
    CHECK(n->type().isA("gaussianSplat"));
}

TEST_CASE("splat node: splatCollision puts a UCX_ mesh of boxes under the splat")
{
    reset();
    const fs::path file = writeCapture();
    const json r = ops::execute("importGaussianSplat", {{"args", {file.generic_string()}}});
    const std::string node = r["node"].get<std::string>();
    const json c = ops::execute("splatCollision", {{"args", {node}}});
    MESSAGE(c.dump());
    CHECK(c["walls"].get<int>() >= 4);
    CHECK(c["floors"].get<int>() >= 2);
    scene::Graph& g = scene::Graph::current();
    scene::Node* n = g.find(node);
    scene::Node* mesh = collisionNode(g, *n);
    REQUIRE(mesh);
    CHECK(mesh->name().starts_with("UCX_"));
    const std::vector<CollisionShape> shapes = collisionShapes(g, *mesh);
    CHECK(shapes.size() == c["boxes"].get<size_t>());
    CHECK(std::all_of(shapes.begin(), shapes.end(), [](const CollisionShape& s) { return s.isBox; }));
    // Running it again replaces the mesh rather than adding one.
    ops::execute("splatCollision", {{"args", {node}}});
    int count = 0;
    for (scene::NodeId id : g.children(n->id()))
        count += g.node(id)->name().starts_with("UCX_") ? 1 : 0;
    CHECK(count == 1);
    // Undo takes the second run back to the first mesh.
    ops::execute("undo", json::object());
    CHECK(collisionNode(g, *n) != nullptr);
}

TEST_CASE("splat node: a clip box keeps only what is inside it")
{
    reset();
    const fs::path file = writeCapture();
    const json r = ops::execute("importGaussianSplat", {{"args", {file.generic_string()}}});
    const std::string node = r["node"].get<std::string>();
    scene::Graph& g = scene::Graph::current();
    const size_t all = worldSplats(g, *g.find(node)).position.size();
    const std::string box = ops::execute("splatClipBox", {{"args", {node}}}).get<std::string>();
    CHECK(worldSplats(g, *g.find(node)).position.size() == all);
    ops::execute("setAttr", {{"args", {box + ".scale", json::array({600.0, 600.0, 600.0})}}});
    const size_t kept = worldSplats(g, *g.find(node)).position.size();
    CHECK(kept < all);
    CHECK(kept > 0);
}
