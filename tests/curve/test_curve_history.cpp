#include <doctest/doctest.h>

#include "TestUtil.h"

#include "io/SceneFile.h"
#include "io/UndoRecord.h"
#include "ops/Command.h"
#include "scene/Graph.h"

#include <algorithm>
#include <utility>

using namespace lila;
using json = nlohmann::json;
namespace ur = io::undoRecord;

namespace
{
json call(const char* cmd, json args = json::object()) { return ops::execute(cmd, args); }

/** The scene as it would save, without what undo doesn't cover, in an order of its own. */
json sceneDoc()
{
    scene::Graph::current().evaluate();
    json d = io::serialize();
    for (const char* k : {"time", "ui", "selection", "renderSettings"})
        d.erase(k);
    for (const char* k : {"nodes", "connections"})
    {
        std::vector<json> items = d[k].get<std::vector<json>>();
        std::ranges::sort(items, {}, [](const json& j) { return j.dump(); });
        d[k] = items;
    }
    return d;
}
} // namespace

TEST_CASE("undo history: a replay of keyed and vertex-edited curves puts the scene back")
{
    static bool installed = false;
    if (!std::exchange(installed, true))
    {
        ur::registerCommands();
        ur::install();
    }
    call("newScene");
    call("undoHistoryRecord");
    const std::string c = call("curve", {{"type", "bezier"}, {"points", {{0, 0, 0}, {10, 0, 0}, {20, 5, 0}}}, {"name", "Path"}});
    call("extrude", {{"args", {c}}});
    call("select", {{"args", {c}}});
    call("selectMode", {{"args", {"vertex"}}});
    call("selectComponents", {{"args", {c}}, {"vertices", {4, 2}}});
    call("moveComponents", {{"by", {1.0, 2.0, 0.5}}});
    call("setPivot", {{"args", {c}}, {"position", {1.0, 0.0, 2.0}}});
    call("selectMode", {{"args", {"object"}}});
    call("setKeyframe");
    call("currentTime", {{"args", {1.0}}});
    call("setAttr", {{"args", {c + ".translate", {4.0, 0.0, 1.0}}}});
    call("setKeyframe");
    call("currentTime", {{"args", {0.4}}});
    SUBCASE("at rest") {}
    SUBCASE("a keyed channel held off its keys") { call("setAttr", {{"args", {c + ".ty", 7.0}}}); }
    ur::flush();
    const json before = sceneDoc();
    const size_t held = scene::Graph::current().heldValues().size();
    {
        ur::Replay replay(true);
        for (size_t e : ur::progression(false))
        {
            replay.show(e);
            scene::Graph::current().evaluate();
        }
    }
    CHECK(sceneDoc() == before);
    CHECK(scene::Graph::current().heldValues().size() == held);
    call("undoHistoryDelete");
    call("newScene");
}
