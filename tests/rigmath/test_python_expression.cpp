#include <doctest/doctest.h>

#include "io/SceneFile.h"
#include "ops/Command.h"
#include "rigmath/PythonExpression.h"
#include "scene/Anim.h"
#include "scene/Graph.h"

#include <string>

using namespace lila;
using namespace lila::scene;
namespace px = lila::scene::pyexpr;

namespace pythonExpressionTests
{
json pCmd(const char* name, json call = json::object()) { return ops::execute(name, call); }
json getAttr(const std::string& plug) { return pCmd("getAttr", {{"args", {plug}}}); }

const PlugValue* input(const px::Call& c, const std::string& name)
{
    for (const auto& [n, v] : c.inputs)
        if (n == name)
            return &v;
    return nullptr;
}

/**
 * A stand-in for Python: "count" counts runs in state and outputs the count plus gain; "aim" copies the matrix input
 * m into out and its translation into at; "nothing" sets no output.
 */
void fakeEvaluator(const px::Call& c, px::Result& r)
{
    r.outputs.assign(c.outputs.size(), std::nullopt);
    auto set = [&](const std::string& name, PlugValue v) {
        for (size_t i = 0; i < c.outputs.size(); ++i)
            if (c.outputs[i].name == name)
                r.outputs[i] = std::move(v);
    };
    if (c.code == "count")
    {
        const int64_t n = c.first || c.state.empty() ? 1 : std::stoll(c.state) + 1;
        r.state = std::to_string(n);
        const PlugValue* gain = input(c, "gain");
        set("count", double(n) + (gain ? std::get<double>(*gain) : 0.0));
        set("frameSeen", c.frame);
    }
    else if (c.code == "aim")
    {
        const glm::dmat4 m = std::get<glm::dmat4>(*input(c, "m"));
        set("out", m);
        set("at", glm::dvec3(m[3]));
        set("label", std::string("ok"));
    }
    else if (c.code == "fail")
        r.error = "line 1: boom";
}

struct Fake
{
    Fake() { px::setEvaluator(&fakeEvaluator); }
    ~Fake() { px::setEvaluator({}); }
};
} // namespace pythonExpressionTests
using namespace pythonExpressionTests;

TEST_CASE("pythonExpression ports: typed inputs and outputs, connected by plug, saved with the scene")
{
    Fake fake;
    pCmd("newScene");
    pCmd("spaceLocator", {{"name", "ctrl"}});
    pCmd("spaceLocator", {{"name", "box"}});
    pCmd("setAttr", {{"args", {"ctrl.tx", 5.0}}});
    const std::string node = pCmd("pythonExpression", {{"name", "aimer"},
                                                       {"code", "aim"},
                                                       {"inputs", {{"m", "ctrl.worldMatrix"}}},
                                                       {"outputs", {{"out", "box.offsetParentMatrix"}, {"at", "vector"}, {"label", "string"}}}});
    json q = pCmd("pythonExpression", {{"args", {node}}, {"query", true}});
    CHECK(q["inputs"]["m"] == "matrix");
    CHECK(q["outputs"]["out"] == "matrix");
    CHECK(q["outputs"]["at"] == "vector");
    CHECK(getAttr("aimer.at")[0].get<double>() == doctest::Approx(5.0));
    CHECK(getAttr("aimer.label") == "ok");
    CHECK(getAttr("aimer.error") == "");
    CHECK(getAttr("box.worldMatrix")[12].get<double>() == doctest::Approx(5.0));

    // Outputs stay outputs through a save and load, and are read-only.
    json doc = io::serialize();
    pCmd("newScene");
    io::deserialize(doc);
    pCmd("setAttr", {{"args", {"ctrl.tx", 7.0}}});
    CHECK(getAttr("aimer.at")[0].get<double>() == doctest::Approx(7.0));
    Graph& g = Graph::current();
    const AttrDef& at = g.attr(g.plug("aimer.at"));
    CHECK((at.flags & AttrOutput) != 0);
    CHECK((at.flags & AttrInput) == 0);
    CHECK_THROWS(pCmd("setAttr", {{"args", {"aimer.label", "x"}}}));

    // Only types that compute added outputs take them.
    CHECK_THROWS(pCmd("addAttr", {{"args", {"box"}}, {"longName", "o"}, {"output", true}}));
    pCmd("addAttr", {{"args", {"aimer"}}, {"longName", "extra"}, {"attributeType", "double"}, {"output", true}});
    CHECK(getAttr("aimer.error").get<std::string>().find("extra") != std::string::npos);
    pCmd("pythonExpression", {{"args", {"aimer"}}, {"remove", {"extra"}}});
    CHECK(getAttr("aimer.error") == "");

    CHECK_THROWS(pCmd("pythonExpression", {{"args", {"aimer"}}, {"inputs", {{"m", "vector"}}}}));
    CHECK_THROWS(pCmd("pythonExpression", {{"inputs", {{"q", "quaternion"}}}}));
}

TEST_CASE("pythonExpression reports errors and unset outputs")
{
    Fake fake;
    pCmd("newScene");
    pCmd("pythonExpression", {{"name", "e"}, {"code", "fail"}, {"outputs", {{"x", "float"}}}});
    CHECK(getAttr("e.error") == "line 1: boom");
    pCmd("pythonExpression", {{"args", {"e"}}, {"code", "nothing"}});
    CHECK(getAttr("e.error") == "the code didn't set x");
    px::setEvaluator({});
    pCmd("setAttr", {{"args", {"e.code", "nothing at all"}}});
    CHECK(getAttr("e.error") == "Python isn't running");
}

TEST_CASE("Code that reads time or frame is given the scene clock")
{
    Fake fake;
    pCmd("newScene");
    const std::string n = pCmd("pythonExpression", {{"code", "x = 1 # time"}}).get<std::string>();
    Graph& g = Graph::current();
    CHECK_FALSE(g.source(g.plug(n + ".time")));
    pCmd("setAttr", {{"args", {n + ".code", "x = 'frame'"}}});
    CHECK_FALSE(g.source(g.plug(n + ".time")));
    pCmd("setAttr", {{"args", {n + ".code", "output = frame * 2"}}});
    CHECK(g.source(g.plug(n + ".time")));
    CHECK(g.source(g.plug(n + ".frame")));
}

TEST_CASE("Stateful pythonExpression: state steps from the start frame, scrubbing matches playback")
{
    Fake fake;
    pCmd("newScene");
    Graph& g = Graph::current();
    const double fps = anim::playback().fps;
    pCmd("pythonExpression", {{"name", "counter"},
                              {"code", "count"},
                              {"inputs", {{"gain", "float"}}},
                              {"outputs", {{"count", "float"}, {"frameSeen", "float"}}},
                              {"stateful", true},
                              {"startFrame", 1}});
    auto at = [&](int frame) {
        g.setTime(frame / fps);
        g.evaluate();
        return getAttr("counter.count").get<double>();
    };
    CHECK(at(1) == doctest::Approx(1.0));
    CHECK(at(2) == doctest::Approx(2.0));
    CHECK(getAttr("counter.frameSeen").get<double>() == doctest::Approx(2.0));
    // Jumping ahead steps every frame between; jumping back reads the cache; before the start holds the first frame.
    CHECK(at(10) == doctest::Approx(10.0));
    CHECK(at(4) == doctest::Approx(4.0));
    CHECK(at(-3) == doctest::Approx(1.0));
    CHECK(at(10) == doctest::Approx(10.0));

    // An input edit re-simulates from where it changes the inputs: everywhere, for an unanimated one.
    pCmd("setAttr", {{"args", {"counter.gain", 100.0}}});
    CHECK(at(10) == doctest::Approx(110.0));

    // A new start frame starts the state there.
    pCmd("setAttr", {{"args", {"counter.startFrame", 5}}});
    CHECK(at(10) == doctest::Approx(106.0));

    // A failing step leaves the error on the node.
    pCmd("setAttr", {{"args", {"counter.code", "fail"}}});
    at(12);
    CHECK(getAttr("counter.error").get<std::string>().find("boom") != std::string::npos);
    pCmd("setAttr", {{"args", {"counter.code", "count"}}});
    CHECK(at(12) == doctest::Approx(108.0));
    CHECK(getAttr("counter.error") == "");

    // Off again, it runs once per evaluation with no state.
    pCmd("setAttr", {{"args", {"counter.stateful", false}}});
    CHECK(at(12) == doctest::Approx(101.0));
}
