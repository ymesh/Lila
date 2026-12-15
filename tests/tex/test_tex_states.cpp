#include "TexTest.h"

#include "core/Paths.h"
#include "scene/Graph.h"
#include "tex/States.h"
#include "tex/TextureSet.h"

#include <filesystem>


using namespace textest;

namespace
{
namespace fs = std::filesystem;

/** A 128 square mask, white over x 64-80, y 32-48. */
fs::path writeMask(const fs::path& dir)
{
    image::Image img{128, 128, std::vector<float>(128 * 128 * 4, 0.0f)};
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x)
        {
            const size_t i = (size_t(y) * 128 + size_t(x)) * 4;
            const float v = x >= 64 && x < 80 && y >= 32 && y < 48 ? 1.0f : 0.0f;
            img.rgba[i] = img.rgba[i + 1] = img.rgba[i + 2] = v;
            img.rgba[i + 3] = 1.0f;
        }
    const fs::path p = dir / "mask.png";
    image::write(p, img, 8);
    return p;
}

/** Face: grey base, a red rough "flush" state over the mask. Returns the state layer's id. */
std::string buildFace(const fs::path& dir)
{
    run("newScene");
    run("texCreateSet", {{"args", {"Face"}}, {"resolution", 128}});
    run("texAddLayer", {{"args", {"Face", "fill"}}, {"material", {{"baseColor", {0.5, 0.5, 0.5, 1}}, {"roughness", 0.5}}}});
    const std::string flush =
        run("texAddLayer", {{"args", {"Face", "fill"}}, {"material", {{"baseColor", {1, 0, 0, 1}}, {"roughness", 0.9}}}})["id"];
    run("texAddMask", {{"args", {"Face", flush, "paint"}}, {"image", paths::toUtf8(writeMask(dir))}});
    return flush;
}
} // namespace

TEST_CASE("tex states: changed rects pad, align and clamp")
{
    image::Image a{16, 16, std::vector<float>(16 * 16 * 4, 0.0f)};
    image::Image b = a;
    CHECK_FALSE(changedRect({{&a, &b}}, 0.01f, 2, 4));
    b.rgba[(5 * 16 + 9) * 4] = 1.0f;
    const auto r = changedRect({{&a, &b}}, 0.01f, 2, 4);
    REQUIRE(r);
    CHECK(*r == PixelRect{4, 0, 12, 8});
    b.rgba[(15 * 16 + 15) * 4 + 2] = 1.0f;
    CHECK(changedRect({{&a, &b}}, 0.01f, 2, 4) == PixelRect{4, 0, 16, 16});
}

TEST_CASE("tex states: atlas packing keeps rects apart and inside a power of two")
{
    const std::vector<PixelRect> rects = {{0, 0, 64, 32}, {10, 10, 42, 74}, {0, 0, 16, 16}, {0, 0, 100, 8}};
    const AtlasLayout l = packAtlas(rects, 0);
    CHECK(std::has_single_bit(unsigned(l.width)));
    CHECK(std::has_single_bit(unsigned(l.height)));
    REQUIRE(l.placements.size() == rects.size());
    for (size_t i = 0; i < rects.size(); ++i)
    {
        const int w = rects[i][2] - rects[i][0], h = rects[i][3] - rects[i][1];
        CHECK(l.placements[i].x + w <= l.width);
        CHECK(l.placements[i].y + h <= l.height);
        for (size_t j = i + 1; j < rects.size(); ++j)
        {
            const int w2 = rects[j][2] - rects[j][0], h2 = rects[j][3] - rects[j][1];
            const bool apart = l.placements[i].x + w <= l.placements[j].x || l.placements[j].x + w2 <= l.placements[i].x ||
                               l.placements[i].y + h <= l.placements[j].y || l.placements[j].y + h2 <= l.placements[i].y;
            CHECK(apart);
        }
    }
}

TEST_CASE("tex states: a state layer follows its weight and exports into the atlas")
{
    const fs::path dir = tempDir("states");
    const std::string flush = buildFace(dir);
    const json r = run("texSetLayerState", {{"args", {"Face", flush, "flush"}}});
    CHECK(r["weight"] == "Face.state_flush");

    scene::Graph& g = scene::Graph::current();
    scene::Node* set = findSet(g, "Face");
    REQUIRE(set);
    CHECK(statesIn(readGraph(*set)) == std::vector<std::string>{"flush"});
    CHECK(stateWeights(*set, {"flush"}).at("flush") == doctest::Approx(1.0));

    // The weight scales the layer in evaluation.
    auto red = [&](double w) {
        run("setAttr", {{"args", {"Face.state_flush", w}}});
        run("texEvaluate", {{"args", {"Face"}}, {"folder", paths::toUtf8(dir / "eval")}, {"channels", {"baseColor"}}, {"format", "exr"}, {"backend", "cpu"}});
        const image::Image img = image::read(dir / "eval" / "Face_baseColor.exr");
        float most = 0.0f;
        for (size_t i = 0; i < img.rgba.size(); i += 4)
            most = std::max(most, img.rgba[i] - img.rgba[i + 1]);
        return most;
    };
    CHECK(red(1.0) > 0.9f);
    CHECK(red(0.5) == doctest::Approx(0.5f).epsilon(0.05));
    CHECK(red(0.0) < 0.01f);

    run("setAttr", {{"args", {"Face.state_flush", 1.0}}});
    const json e = run("texExport", {{"args", {"Face"}}, {"preset", "unreal"}, {"folder", paths::toUtf8(dir / "export")}, {"backend", "cpu"}});
    // Base maps are the set with the state off, whatever its weight.
    for (const json& o : e["outputs"])
        if (o["map"] == "baseColor")
        {
            const image::Image base = image::read(paths::fromUtf8(o["file"].get<std::string>()));
            for (size_t i = 0; i < base.rgba.size(); i += 4)
                REQUIRE(std::abs(base.rgba[i] - base.rgba[i + 1]) < 0.02f);
        }
    const json states = e["states"];
    REQUIRE(states.is_object());
    REQUIRE(states["states"].size() == 1);
    const json st = states["states"][0];
    CHECK(st["name"] == "flush");
    const std::vector<int> rect = st["rect"];
    CHECK(rect[0] == 56);
    CHECK(rect[2] == 88);
    CHECK(rect[3] - rect[1] == 32);
    CHECK(fs::exists(paths::fromUtf8(states["manifest"].get<std::string>())));
    bool sawColour = false;
    for (const json& o : states["outputs"])
    {
        const fs::path f = paths::fromUtf8(o["file"].get<std::string>());
        CHECK(f.stem().string().ends_with("_States"));
        REQUIRE(fs::exists(f));
        if (o["map"] == "baseColor")
        {
            const image::Image atlas = image::read(f);
            CHECK(atlas.width == states["atlasSize"][0]);
            // The atlas holds the composite with the state on: red at the rect's centre.
            const std::vector<double> a = st["atlas"];
            const int cx = int((a[0] + a[2]) * 0.5 * atlas.width), cy = int((a[1] + a[3]) * 0.5 * atlas.height);
            const size_t i = (size_t(cy) * size_t(atlas.width) + size_t(cx)) * 4;
            CHECK(atlas.rgba[i] > 0.9f);
            CHECK(atlas.rgba[i + 1] < 0.1f);
            sawColour = true;
        }
    }
    CHECK(sawColour);

    // Clearing the state removes its weight attribute.
    run("texSetLayerState", {{"args", {"Face", flush, ""}}});
    CHECK(set->type().attrIndex("state_flush") < 0);
    CHECK(statesIn(readGraph(*set)).empty());
}

TEST_CASE("tex states: a morph target driver names the state and drives it")
{
    const fs::path dir = tempDir("states_morph");
    const std::string flush = buildFace(dir);
    const std::string head = run("polyCube", {{"name", "Head"}})[0];
    const std::string brow = run("polyCube", {{"name", "browRaise"}})[0];
    run("morph", {{"args", {brow, head}}});
    const std::string target = run("morphTargets", {{"args", {head}}})[0]["node"];
    const json r = run("texSetLayerState", {{"args", {"Face", flush}}, {"driver", target + ".weight"}});
    CHECK(r["state"] == "browRaise");
    run("setAttr", {{"args", {target + ".weight", 0.25}}});
    scene::Node* set = findSet(scene::Graph::current(), "Face");
    CHECK(stateWeights(*set, {"browRaise"}).at("browRaise") == doctest::Approx(0.25));
}
