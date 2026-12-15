#include "TexPaintTest.h"

#include "render/PaintGpu.h"
#include "tex/PaintStrokes.h"

using namespace textest;
namespace gp = lila::render::paint;

namespace
{
json strokeAt(double x, const std::vector<double>& rgb)
{
    json dabs = json::array();
    for (double z : {-10.0, 0.0, 10.0})
        dabs.push_back({{"position", {x, 0.0, z}}, {"radius", 6.0}});
    return {{"space", "surface"}, {"mesh", "Panel"}, {"brush", brushJson()}, {"payload", {{"channels", {{"baseColor", rgb}}}}}, {"dabs", dabs}};
}

json layerOf(const std::string& id)
{
    const json stack = run("texLayerStack", {{"args", {"Set"}}});
    for (const json& l : stack["layers"])
        if (l["id"] == id)
            return l;
    return {};
}

/** Every channel the layer reads is its own buffer's, so a stroke on it paints where it reads. */
bool readsOwnBuffer(const std::string& id)
{
    const json l = layerOf(id);
    bool own = !l["paint"].empty();
    for (const auto& [channel, ref] : l["paint"].items())
        own = own && ref.get<std::string>() == tex::paint::imageRef(id, channel);
    return own;
}
} // namespace

TEST_CASE("texture paint duplicate: a duplicated or pasted paint layer owns a copy of the paint and keeps it when painted")
{
    if (!gpu())
        return;
    newScene();
    addMesh("Panel", seamPanel());
    run("select", {{"args", {"Panel"}}});
    run("createMaterial", {{"args", {"M_Set"}}});
    run("assignMaterial", {{"args", {"M_Set"}}});
    scene::Node& set = makeSet("Set", 128);
    const std::string source = run("texAddLayer", {{"args", {"Set", "paint"}}})["id"];
    paintStroke("Set", source, strokeAt(30.0, {1.0, 0.0, 0.0}));

    // As the panel's Duplicate does it: saved as a smart material and applied above the source.
    const std::string file = (tempDir("dup") / "dup.lilasmart").string();
    run("texSaveSmartMaterial", {{"args", {"Set", source, file}}, {"name", "dup"}});
    const std::string dup = run("texApplySmartMaterial", {{"args", {"Set", file}}, {"above", source}, {"addMaps", false}})["layer"];
    CHECK(readsOwnBuffer(dup));
    REQUIRE(tex::paint::readPaint(set)->buffer(dup));
    CHECK(tex::paint::readPaint(set)->buffer(dup)->strokes.size() == 1);

    // Exports read the copy and its source as one image while they hold the same strokes; unpainted channels are a texel.
    {
        const auto a = gp::exportImage(set, tex::paint::externalName(source, "baseColor"));
        const auto b = gp::exportImage(set, tex::paint::externalName(dup, "baseColor"));
        REQUIRE(a);
        CHECK(a == b);
        CHECK(a->width == 128);
        const auto blank = gp::exportImage(set, tex::paint::externalName(dup, "metallic"));
        REQUIRE(blank);
        CHECK(blank->width == 1);
        CHECK(blank->rgba[3] == 0.0f);
    }

    // A stroke elsewhere on the copy keeps the paint it came with, and leaves the source alone.
    paintStroke("Set", dup, strokeAt(-30.0, {0.0, 1.0, 0.0}));
    const image::Image copy = gp::readChannel(set.id(), dup, "baseColor");
    CHECK(at(copy, seamUv(1, 30.0, 0.0))[3] > 0.5f);
    CHECK(at(copy, seamUv(1, 30.0, 0.0))[0] > 0.5f);
    CHECK(at(copy, seamUv(0, -30.0, 0.0))[1] > 0.5f);
    CHECK(tex::paint::readPaint(set)->buffer(source)->strokes.size() == 1);
    CHECK(at(gp::readChannel(set.id(), source, "baseColor"), seamUv(0, -30.0, 0.0))[3] < 0.1f);

    const std::string text = run("texCopyLayers", {{"args", {"Set", source}}});
    const std::string pasted = run("texPasteLayers", {{"args", {"Set", text}}})["layers"][0];
    CHECK(readsOwnBuffer(pasted));
    REQUIRE(tex::paint::readPaint(set)->buffer(pasted));
    CHECK(tex::paint::readPaint(set)->buffer(pasted)->strokes.size() == 1);

    // One undo takes the pasted layer and its buffer away.
    run("undo");
    CHECK(!tex::paint::readPaint(set)->buffer(pasted));
}
