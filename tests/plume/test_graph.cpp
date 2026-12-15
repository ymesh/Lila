#include <doctest/doctest.h>

#include "extensions/ExtensionManager.h"
#include "gn/Gn.h"
#include "gn/NodeLib.h"
#include "gn/Texture.h"
#include "ops/Command.h"
#include "scene/Graph.h"

#include <cmath>

using namespace lila;
using json = nlohmann::json;

namespace
{
json runGraph(const char* name, json call = json::object()) { return ops::execute(name, call); }
json graphArgs(std::initializer_list<json> a) { return {{"args", json(a)}}; }

/** A small domain with no emitters and an empty graph, so only the graph acts. */
struct Bench
{
    std::string domain, graph = "G";

    Bench()
    {
        if (!ops::find("plumeCreateGraph"))
            REQUIRE(extensions::ExtensionManager::get().load(LILA_TEST_PLUME_PACKAGE) == "Plume");
        runGraph("newScene");
        json made = runGraph("plumeCreate", {{"preset", "smoke"}, {"name", "Plume"}});
        domain = made["domain"];
        set(made["emitters"][0].get<std::string>() + ".enabled", false);
        set(domain + ".size", json::array({128, 128, 128}));
        set(domain + ".voxelSize", 8.0);
        set(domain + ".startFrame", 1);
        set(domain + ".device", "cpu");
        set(domain + ".turbulence", 0.0);
        set(domain + ".vorticity", 0.0);
        runGraph("gnCreateGroup", graphArgs({graph}));
        set(domain + ".graph", graph);
    }
    static void set(const std::string& plug, json v) { runGraph("setAttr", graphArgs({plug, std::move(v)})); }
    void value(const std::string& socket, json v) { runGraph("gnSetValue", graphArgs({graph, socket, std::move(v)})); }
    std::string add(const char* type, json values = json::object())
    {
        const std::string n = runGraph("gnAddNode", graphArgs({graph, type}));
        for (const auto& [k, v] : values.items())
            value(n + "." + k, v);
        return n;
    }
    void link(const std::string& from, const std::string& to) { runGraph("gnConnect", graphArgs({graph, from, to})); }
    json frame(int f) { return runGraph("plumeInfo", {{"args", {domain}}, {"frame", f}})["frame"]; }
    std::string failure(int f)
    {
        try
        {
            runGraph("plumeSimulate", {{"args", {domain}}, {"frame", f}});
            return {};
        }
        catch (const std::exception& e)
        {
            return e.what();
        }
    }
};
} // namespace

TEST_CASE("plume graph: the starter graph emits and follows its values")
{
    Bench b;
    Bench::set(b.domain + ".graph", "");
    b.graph = runGraph("plumeCreateGraph", graphArgs({b.domain})).get<std::string>();
    const double before = b.frame(4)["totalDensity"];
    CHECK(before > 0.0);
    b.value("Source.smoke", 3.0);
    CHECK(b.frame(4)["totalDensity"].get<double>() > before * 2.0);
}

TEST_CASE("plume graph: a masked source fills just its shape")
{
    Bench b;
    const std::string shape = b.add("PlumeShape", {{"shape", "box"}});
    b.value(shape + ".center", json::array({0, 64, 0}));
    b.value(shape + ".size", json::array({32, 32, 32}));
    b.value(shape + ".softness", 0.1);
    const std::string source = b.add("PlumeSource", {{"smoke", 2.0}, {"temperature", 0.0}});
    b.link(shape + ".mask", source + ".mask");
    const json f = b.frame(1);
    CHECK(f["peakDensity"].get<double>() == doctest::Approx(2.0).epsilon(0.02));
    CHECK(f["totalDensity"].get<double>() == doctest::Approx(4 * 4 * 4 * 2.0).epsilon(0.05));
    CHECK(f["centre"][1].get<double>() == doctest::Approx(64.0).epsilon(0.03));
}

TEST_CASE("plume graph: fields, curves and math read what they say")
{
    Bench b;
    const std::string fields = b.add("PlumeFields"), xyz = b.add("SeparateXYZ"), map = b.add("MapRange", {{"fromMin", 0.0}, {"fromMax", 128.0}});
    const std::string curve = b.add("PlumeCurve", {{"points", "0 0, 0.5 1, 1 0"}, {"interpolation", "linear"}});
    const std::string source = b.add("PlumeSource", {{"temperature", 0.0}});
    b.link(fields + ".position", xyz + ".vector");
    b.link(xyz + ".y", map + ".value");
    b.link(map + ".result", curve + ".value");
    b.link(curve + ".value", source + ".smoke");
    const json f = b.frame(1);
    // A tent over height: symmetric about the middle, half its peak on average.
    CHECK(f["centre"][1].get<double>() == doctest::Approx(64.0).epsilon(0.02));
    CHECK(f["totalDensity"].get<double>() == doctest::Approx(16 * 16 * 16 * 0.5).epsilon(0.05));
}

TEST_CASE("plume graph: a force moves the gas and a solid keeps it out")
{
    Bench b;
    const std::string ball = b.add("PlumeShape", {{"radius", 20.0}});
    b.value(ball + ".center", json::array({0, 64, 0}));
    const std::string source = b.add("PlumeSource", {{"temperature", 0.0}});
    b.link(ball + ".mask", source + ".mask");
    Bench::set(b.domain + ".smokeWeight", 0.0);
    const double still = b.frame(8)["centre"][0];
    const std::string force = b.add("PlumeForceField");
    b.value(force + ".acceleration", json::array({900, 0, 0}));
    b.link(ball + ".mask", force + ".mask");
    CHECK(b.frame(8)["centre"][0].get<double>() > still + 3.0);
    const std::string solid = b.add("PlumeSolid");
    b.link(ball + ".mask", solid + ".mask");
    CHECK(b.frame(1)["totalDensity"].get<double>() < 32.0);
}

TEST_CASE("plume graph: a custom grid is kept, carried and read back")
{
    Bench b;
    const std::string ball = b.add("PlumeShape", {{"radius", 24.0}});
    b.value(ball + ".center", json::array({0, 64, 0}));
    const std::string put = b.add("PlumeSet", {{"stage", "emit"}, {"grid", "custom"}, {"name", "dust"}, {"operation", "set"}});
    b.value(put + ".value", 1.0);
    b.link(ball + ".mask", put + ".mask");
    const std::string read = b.add("PlumeCustomGrid", {{"name", "dust"}});
    const std::string show = b.add("PlumeSet", {{"stage", "dissipate"}, {"grid", "density"}, {"operation", "set"}});
    b.link(read + ".value", show + ".value");
    const json f = b.frame(2);
    CHECK(f["peakDensity"].get<double>() == doctest::Approx(1.0).epsilon(0.05));
    CHECK(f["totalDensity"].get<double>() > 50.0);
}

TEST_CASE("plume graph: a wrangle writes grids and velocity, and its errors name the line")
{
    Bench b;
    const std::string w = b.add("PlumeWrangle", {{"stage", "emit"}});
    b.value(w + ".code", "if (length(position - float3(0, 64, 0)) < a)\n    density = b;");
    b.value(w + ".a", 20.0);
    b.value(w + ".b", 1.5);
    CHECK(b.frame(1)["peakDensity"].get<double>() == doctest::Approx(1.5).epsilon(0.02));
    b.value(w + ".code", "density = 1.0;\nnonsense(3);");
    const std::string err = b.failure(1);
    INFO(err);
    CHECK(err.find("nonsense") != std::string::npos);
    CHECK(err.find("2 | nonsense") != std::string::npos);
    b.value(w + ".code", "velocity.x += 500.0 * dt;");
    CHECK(b.failure(1).empty());
}

TEST_CASE("plume graph: group inputs read the domain's attribute of their name")
{
    Bench b;
    runGraph("gnAddInput", graphArgs({b.graph, "amount", "float"}));
    const std::string source = b.add("PlumeSource", {{"temperature", 0.0}});
    b.link("GroupInput.amount", source + ".smoke");
    runGraph("addAttr", {{"args", {b.domain}}, {"longName", "amount"}, {"attributeType", "double"}});
    Bench::set(b.domain + ".amount", 0.75);
    CHECK(b.frame(1)["peakDensity"].get<double>() == doctest::Approx(0.75).epsilon(0.02));
}

TEST_CASE("plume graph: what can't run is named, not skipped")
{
    Bench b;
    const std::string source = b.add("PlumeSource");
    const std::string bad = b.add("WaveTexture");
    b.link(bad + ".fac", source + ".mask");
    const std::string err = b.failure(1);
    INFO(err);
    CHECK(err.find(bad) != std::string::npos);
    CHECK(err.find("WaveTexture") != std::string::npos);
    Bench::set(b.domain + ".graph", "Missing");
    CHECK(b.failure(1).find("Missing") != std::string::npos);
}

TEST_CASE("plume graph: every math operation compiles, and the values match geometry nodes")
{
    Bench b;
    const std::string m = b.add("Math"), source = b.add("PlumeSource", {{"temperature", 0.0}});
    b.link(m + ".value", source + ".smoke");
    const std::vector<std::string> all = gn::findDecl("Math")->prop("operation")->options;
    REQUIRE(all.size() > 30);
    const std::map<std::string, double> known = {{"add", 1.1}, {"multiplyAdd", 0.58}, {"power", std::pow(0.7, 0.4)}, {"flooredModulo", 0.3}, {"snap", 0.4},
                                                 {"pingpong", 0.1}, {"cosine", std::cos(0.7)}, {"divide", 1.75}, {"wrap", 0.4 - 0.0 - (0.4 - 0.3) + 0.0}};
    for (const std::string& op : all)
    {
        b.value(m + ".operation", op);
        const gn::Group grp = gn::readGroup(*gn::findGroupNode(scene::Graph::current(), b.graph));
        for (const auto& [id, v] : std::map<std::string, double>{{"a", 0.7}, {"b", 0.4}, {"c", 0.3}})
            if (gn::findDecl("Math")->socketsFor(grp, *grp.node(m)).inputIndex(id) >= 0)
                b.value(m + "." + id, v);
        const std::string err = b.failure(1);
        INFO(op << ": " << err);
        CHECK(err.empty());
        if (auto it = known.find(op); it != known.end() && op != "wrap")
            CHECK(b.frame(1)["peakDensity"].get<double>() == doctest::Approx(it->second).epsilon(0.02));
    }
}

TEST_CASE("plume: solo silences the other sources of its kind")
{
    Bench b;
    Bench::set(b.domain + ".graph", "");
    const std::string e1 = runGraph("plumeAddEmitter", {{"args", {b.domain}}})[0], e2 = runGraph("plumeAddEmitter", {{"args", {b.domain}}})[0];
    Bench::set(e1 + ".translate", json::array({-40, 30, 0}));
    Bench::set(e2 + ".translate", json::array({40, 30, 0}));
    CHECK(std::abs(b.frame(1)["centre"][0].get<double>()) < 6.0);
    Bench::set(e2 + ".solo", true);
    CHECK(b.frame(1)["centre"][0].get<double>() > 30.0);
}

TEST_CASE("plume graph: a mesh mask fills the mesh and follows it")
{
    Bench b;
    const std::string box = runGraph("polyCube", {{"name", "Solid"}, {"width", 32.0}, {"height", 32.0}, {"depth", 32.0}})[0];
    Bench::set(box + ".translate", json::array({0, 64, 0}));
    const std::string mesh = b.add("PlumeMesh", {{"mesh", box}, {"softness", 0.1}});
    const std::string source = b.add("PlumeSource", {{"smoke", 2.0}, {"temperature", 0.0}});
    b.link(mesh + ".mask", source + ".mask");
    json f = b.frame(1);
    CHECK(f["peakDensity"].get<double>() == doctest::Approx(2.0).epsilon(0.02));
    CHECK(f["totalDensity"].get<double>() == doctest::Approx(4 * 4 * 4 * 2.0).epsilon(0.05));
    CHECK(f["centre"][1].get<double>() == doctest::Approx(64.0).epsilon(0.03));
    Bench::set(box + ".translate", json::array({0, 40, 0}));
    f = b.frame(1);
    CHECK(f["centre"][1].get<double>() == doctest::Approx(40.0).epsilon(0.05));
    b.value(mesh + ".mesh", "Nothing");
    CHECK(b.failure(1).find("no mesh named 'Nothing'") != std::string::npos);
}

TEST_CASE("plume graph: Voronoi gives what the geometry node gives")
{
    Bench b;
    const std::string voronoi = b.add("VoronoiTexture");
    const std::string source = b.add("PlumeSource", {{"temperature", 0.0}});
    const std::string fields = b.add("PlumeFields");
    b.link(fields + ".position", voronoi + ".vector");
    b.value(voronoi + ".scale", 0.02);
    for (const char* dims : {"2D", "3D", "4D"})
        for (const char* feature : {"f1", "f2", "smoothF1", "distanceToEdge"})
        {
            CAPTURE(dims);
            CAPTURE(feature);
            b.value(voronoi + ".dimensions", dims);
            b.value(voronoi + ".feature", feature);
            b.link(voronoi + ".distance", source + ".smoke");
            const double got = b.frame(1)["totalDensity"];

            // The same field on points at the voxel centres, summed by the geometry node itself.
            gn::tex::VoronoiParams p;
            p.dimensions = dims[0] - '0';
            p.feature = feature == std::string("f1")   ? gn::tex::VoronoiFeature::F1
                        : feature == std::string("f2") ? gn::tex::VoronoiFeature::F2
                        : feature == std::string("smoothF1") ? gn::tex::VoronoiFeature::SmoothF1 : gn::tex::VoronoiFeature::DistanceToEdge;
            p.scale = 0.02;
            double want = 0.0;
            for (int k = 0; k < 16; ++k)
                for (int j = 0; j < 16; ++j)
                    for (int i = 0; i < 16; ++i)
                        want += std::max(0.0, gn::tex::voronoi(p, glm::dvec3(i * 8 - 60, j * 8 + 4, k * 8 - 60), 0.0).distance);
            CHECK(got == doctest::Approx(want).epsilon(0.02));
        }
}

TEST_CASE("plume graph: 4D noise changes with its w and colours differ per channel")
{
    Bench b;
    const std::string noise = b.add("NoiseTexture", {{"dimensions", "4D"}});
    b.value(noise + ".scale", 0.05);
    const std::string source = b.add("PlumeSource", {{"temperature", 0.0}});
    b.link(noise + ".fac", source + ".smoke");
    const double at0 = b.frame(1)["totalDensity"];
    CHECK(at0 > 0.0);
    b.value(noise + ".w", 37.3);
    CHECK(b.frame(1)["totalDensity"].get<double>() != doctest::Approx(at0).epsilon(1e-5));
    const std::string xyz = b.add("SeparateXYZ");
    b.link(noise + ".color", xyz + ".vector");
    b.link(xyz + ".y", source + ".smoke");
    CHECK(b.frame(1)["totalDensity"].get<double>() > 0.0);
}
