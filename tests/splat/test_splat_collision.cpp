#include "SynthScene.h"
#include "splat/SplatCollision.h"

#include "ops/Command.h"
#include "scene/Graph.h"

#include <doctest/doctest.h>

#include <cstdlib>
#include <filesystem>

using namespace lila::splat;

namespace
{
bool inside(const std::vector<CollisionBox>& boxes, const glm::dvec3& p)
{
    for (const CollisionBox& b : boxes)
    {
        const glm::dvec3 l = glm::transpose(b.axes) * (p - b.center);
        if (std::abs(l.x) <= b.half.x && std::abs(l.y) <= b.half.y && std::abs(l.z) <= b.half.z)
            return true;
    }
    return false;
}

size_t count(const std::vector<CollisionBox>& boxes, const char* kind)
{
    return size_t(std::count_if(boxes.begin(), boxes.end(), [&](const CollisionBox& b) { return b.kind == kind; }));
}
} // namespace

TEST_CASE("splat collision: a house and its street become walls, floors, a ceiling and an object")
{
    const SplatSet s = splattest::house();
    CollisionStats st;
    const std::vector<CollisionBox> boxes = collisionBoxes(splattest::world(s), CollisionOptions{}, &st);
    MESSAGE("boxes ", boxes.size(), " floors ", st.floors, " ceilings ", st.ceilings, " walls ", st.walls, " objects ", st.objects);
    CHECK(boxes.size() < 400);
    CHECK(count(boxes, "floor") >= 2); // the house floor and the street
    CHECK(count(boxes, "ceiling") >= 1);
    CHECK(count(boxes, "wall") >= 4);
    CHECK(count(boxes, "object") >= 1);

    // Standing on the floor and on the street.
    CHECK(inside(boxes, {300, -5, 250}));
    CHECK(inside(boxes, {-200, -25, -600}));
    // Walls block, all along them.
    for (double x : {50.0, 150.0, 450.0, 550.0})
        CHECK(inside(boxes, {x, 120, 0}));
    for (double z : {50.0, 250.0, 450.0})
    {
        CHECK(inside(boxes, {0, 120, z}));
        CHECK(inside(boxes, {300 + 0 * z, 120, 500}));
    }
    // The doorway stays open, the window is filled.
    CHECK_FALSE(inside(boxes, {295, 100, 0}));
    CHECK(inside(boxes, {600, 150, 250}));
    // The room's air and the street's are free.
    CHECK_FALSE(inside(boxes, {300, 120, 250}));
    CHECK_FALSE(inside(boxes, {-40, 80, -130}));
    // The car's flat sides and roof become slabs around it; the round bush becomes a solid object.
    CHECK(inside(boxes, {300, 130, -410}));
    CHECK(inside(boxes, {105, 60, -410}));
    CHECK(inside(boxes, {300, 60, -495}));
    CHECK(inside(boxes, {-150, 45, -250}));
}

TEST_CASE("splat collision: noise and blur are left out")
{
    SplatSet s = splattest::house();
    // A blurry floater over the room, and splats too faint to be surface.
    for (int i = 0; i < 40; ++i)
    {
        s.position.push_back({300.0f + float(i), 180.0f, 250.0f});
        s.scale.push_back({80.0f, 80.0f, 80.0f});
        s.rotation.push_back(glm::quat(1, 0, 0, 0));
        s.opacity.push_back(0.9f);
        s.color.push_back(glm::vec3(1.0f));
        s.position.push_back({200.0f, 100.0f + float(i), 300.0f});
        s.scale.push_back({2.0f, 2.0f, 2.0f});
        s.rotation.push_back(glm::quat(1, 0, 0, 0));
        s.opacity.push_back(0.1f);
        s.color.push_back(glm::vec3(1.0f));
    }
    const std::vector<CollisionBox> boxes = collisionBoxes(splattest::world(s), CollisionOptions{});
    CHECK_FALSE(inside(boxes, {310, 180, 250}));
    CHECK_FALSE(inside(boxes, {200, 120, 300}));
}

TEST_CASE("splat collision: walls reach the floor and ceiling, and floating noise is dropped")
{
    SplatSet s = splattest::house();
    // A noise blob in the middle of the room, touching nothing.
    std::mt19937 rng(11);
    splattest::addBall(s, {300, 130, 250}, 25, rng);
    CollisionStats st;
    const std::vector<CollisionBox> boxes = collisionBoxes(splattest::world(s), CollisionOptions{}, &st);
    CHECK(st.dropped >= 1);
    CHECK_FALSE(inside(boxes, {300, 130, 250}));
    // No slot between the walls and the floor or ceiling.
    CHECK(inside(boxes, {0, 2, 250}));
    CHECK(inside(boxes, {0, 248, 250}));
    const CollisionReport r = collisionReport(splattest::world(s), boxes, false);
    MESSAGE("coverage ", r.coverage, " free ", r.freeSpace, " boxes ", r.boxes);
    CHECK(r.coverage > 0.95);
    CHECK(r.freeSpace > 0.85);
}

TEST_CASE("splat collision: real captures" * doctest::skip(std::getenv("LILA_SPLAT_SAMPLES") == nullptr))
{
    // Measured, not judged: how much of each capture's surface the boxes reach and how much room is left to stand.
    const std::filesystem::path dir = std::getenv("LILA_SPLAT_SAMPLES");
    for (const char* name : {"apartment.sog", "hotel-culpture.compressed.ply", "knock-community-hall.sog"})
    {
        lila::ops::execute("newScene", lila::json::object());
        const lila::json r = lila::ops::execute("importGaussianSplat", {{"args", {(dir / name).generic_string()}}});
        const lila::json c = lila::ops::execute("splatCollision", {{"args", {r["node"]}}});
        MESSAGE(std::string(name), ": ", c.dump());
        // Measured on 2026-12-06: coverage 0.95 to 1.0, room to stand 0.55 (a furnished hotel hall) to 0.89, 410 to 730 boxes.
        CHECK(c["coverage"].get<double>() > 0.9);
        CHECK(c["freeSpace"].get<double>() > 0.5);
        CHECK(c["boxes"].get<int>() < 900);
    }
}
