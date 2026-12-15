#include <doctest/doctest.h>

#include "ops/Command.h"
#include "core/ExtensionContext.h"
#include "core/MainQueue.h"
#include "mcp/McpServer.h"
#include "python/Python.h"
#include "render/Renderer.h"

#include "core/Paths.h"

#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <future>
#include <set>
#include <thread>

using namespace lila;
using json = nlohmann::json;

namespace
{
constexpr int kPort = 18741;
constexpr const char* kToken = "test-token";

mcp::Server& server()
{
    mcp::Server& s = mcp::Server::get();
    if (!s.running())
        REQUIRE(s.start(kPort, kToken));
    return s;
}

struct Reply
{
    int status = 0;
    json body;
};

/** POSTs from a worker thread while this (main) thread drains the queue tool calls hop onto. */
Reply post(const json& body, const std::string& token = kToken)
{
    server();
    auto fut = std::async(std::launch::async, [body, token] {
        httplib::Client c("127.0.0.1", kPort);
        c.set_read_timeout(120, 0);
        httplib::Headers h;
        if (!token.empty())
            h.emplace("Authorization", "Bearer " + token);
        auto res = c.Post("/mcp", h, body.dump(), "application/json");
        Reply r;
        if (res)
        {
            r.status = res->status;
            r.body = json::parse(res->body, nullptr, false);
        }
        return r;
    });
    while (fut.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready)
        mainq::drain();
    return fut.get();
}

json call(const std::string& method, const json& params = json::object())
{
    Reply r = post({{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", params}});
    REQUIRE(r.status == 200);
    return r.body;
}

std::string base64Decode(const std::string& in)
{
    static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = -8;
    for (char c : in)
    {
        size_t i = chars.find(c);
        if (i == std::string::npos)
            break;
        val = (val << 6) + int(i);
        bits += 6;
        if (bits >= 0)
        {
            out.push_back(char((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}
} // namespace

TEST_CASE("mcp: auth, initialize with instructions, and every capability listed")
{
    CHECK(post({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "ping"}}, "").status == 401);

    json init = call("initialize", {{"protocolVersion", "2025-06-18"}});
    json caps = init["result"]["capabilities"];
    CHECK(caps.contains("tools"));
    CHECK(caps.contains("resources"));
    CHECK(caps.contains("prompts"));
    std::string instructions = init["result"]["instructions"];
    CHECK(instructions.find("Blender") != std::string::npos);
    CHECK(instructions.find("lila://guide/modeling") != std::string::npos);

    std::set<std::string> tools;
    json listed = call("tools/list");
    for (const json& t : listed["result"]["tools"])
        tools.insert(t["name"].get<std::string>());
    for (const char* t : {"execute_python", "list_commands", "scene_summary", "mesh_info", "mesh_check", "viewport_capture", "capture_turntable", "read_guide"})
        CHECK_MESSAGE(tools.contains(t), t);
}

TEST_CASE("mcp: guides as resources, model_asset as a prompt")
{
    std::set<std::string> uris;
    json listed = call("resources/list");
    for (const json& r : listed["result"]["resources"])
        uris.insert(r["uri"].get<std::string>());
    CHECK(uris.contains("lila://guide/modeling"));
    CHECK(uris.contains("lila://guide/api"));
    CHECK(uris.contains("lila://examples/low-poly-dog"));

    json guide = call("resources/read", {{"uri", "lila://guide/modeling"}});
    std::string text = guide["result"]["contents"][0]["text"];
    CHECK(text.find("selectComponentsWhere") != std::string::npos);
    std::string api = call("resources/read", {{"uri", "lila://guide/api"}})["result"]["contents"][0]["text"];
    CHECK(api.find("findComponents") != std::string::npos); // the generated command index
    CHECK(call("resources/read", {{"uri", "lila://nope"}}).contains("error"));

    auto guideText = [](json args) {
        return call("tools/call", {{"name", "read_guide"}, {"arguments", args}})["result"]["content"][0]["text"].get<std::string>();
    };
    const std::string materials = guideText({{"topic", "materials"}});
    CHECK(materials.find("texBuildGraph") != std::string::npos);
    CHECK(materials.find("`materialBlend`") != std::string::npos); // the generated texture node catalogue
    CHECK(guideText({{"topic", "geometry-nodes"}}).find("gnBuildGroup") != std::string::npos);
    const std::string list = guideText(json::object());
    for (const char* g : {"modeling", "materials", "geometry-nodes", "settlement", "masonry", "foliage", "terrain"})
        CHECK_MESSAGE(list.find(std::string("- ") + g + ":") != std::string::npos, g);
    CHECK(guideText({{"topic", "nope"}}).starts_with("No guide 'nope'"));

    json prompts = call("prompts/list")["result"]["prompts"];
    REQUIRE(prompts.size() >= 2);
    std::set<std::string> names;
    for (const json& pr : prompts)
        names.insert(pr["name"].get<std::string>());
    CHECK(names.count("model_asset") == 1);
    CHECK(names.count("dress_scene") == 1);
    json p = call("prompts/get", {{"name", "model_asset"}, {"arguments", {{"subject", "a small cute dog"}}}});
    std::string msg = p["result"]["messages"][0]["content"]["text"];
    CHECK(msg.find("a small cute dog") != std::string::npos);
    CHECK(msg.find("{{") == std::string::npos);
}

TEST_CASE("mcp: an extension's resources and prompts leave with it")
{
    mcp::Server& s = mcp::Server::get();
    auto listed = [&s](const char* method, const char* key, const char* field, const std::string& value) {
        json r = s.handle({{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}})["result"][key];
        return std::any_of(r.begin(), r.end(), [&](const json& e) { return e[field] == value; });
    };
    {
        ext::Context ctx("mcpTestExtension");
        CHECK(s.addResource(ctx, {.uri = "lila://test/owned", .name = "Owned", .read = [] { return std::string("x"); }}));
        CHECK(s.addPrompt(ctx, {.name = "owned_prompt", .get = [](const json&) { return std::string("y"); }}));
        ext::Context other("otherExtension");
        CHECK_FALSE(s.addResource(other, {.uri = "lila://test/owned", .name = "Taken"}));
        CHECK_FALSE(s.addPrompt(other, {.name = "owned_prompt"}));
        CHECK(listed("resources/list", "resources", "uri", "lila://test/owned"));
        CHECK(listed("prompts/list", "prompts", "name", "owned_prompt"));
        ctx.unloadAll();
    }
    CHECK_FALSE(listed("resources/list", "resources", "uri", "lila://test/owned"));
    CHECK_FALSE(listed("prompts/list", "prompts", "name", "owned_prompt"));
}

TEST_CASE("mcp: scene_summary and mesh_info describe meshes")
{
    ops::execute("newScene", json::object());
    ops::execute("polyCube", {{"name", "Box"}, {"subdivisionsX", 2}});
    ops::execute("setSymmetry", {{"args", {"Box"}}, {"axis", "x"}});
    json summary = call("tools/call", {{"name", "scene_summary"}, {"arguments", json::object()}});
    CHECK(summary["result"]["isError"] == false);
    std::string text = summary["result"]["content"][0]["text"];
    CHECK(text.find("Box (mesh)") != std::string::npos);
    CHECK(text.find("10 faces") != std::string::npos);
    CHECK(text.find("symmetry x") != std::string::npos);

    json info = call("tools/call", {{"name", "mesh_info"}, {"arguments", {{"mesh", "Box"}}}});
    json stats = json::parse(info["result"]["content"][0]["text"].get<std::string>());
    CHECK(stats["closed"] == true);
    CHECK(stats["quads"] == 10);

    json check = call("tools/call", {{"name", "mesh_check"}, {"arguments", {{"mesh", "Box"}}}});
    std::string report = check["result"]["content"][0]["text"];
    CHECK(report.starts_with("Box: OK | 10 faces"));
    CHECK(report.find("1 shell |") != std::string::npos);
    ops::execute("polyCube", {{"name", "Bit"}, {"position", {0, 5, 0}}});
    ops::execute("polyCombine", {{"args", {"Box", "Bit"}}, {"name", "Two"}});
    report = call("tools/call", {{"name", "mesh_check"}, {"arguments", {{"mesh", "Two"}}}})["result"]["content"][0]["text"];
    CHECK(report.find("PROBLEMS") != std::string::npos);
    CHECK(report.find("shell 1: 6 faces") != std::string::npos);
    CHECK(report.find("ISSUE: 2 shells") != std::string::npos);

    json bad =call("tools/call", {{"name", "mesh_info"}, {"arguments", {{"mesh", "Nope"}}}});
    CHECK(bad["result"]["isError"] == true);
}

TEST_CASE("mcp: execute_python reports scene changes and rolls back a failed script")
{
    REQUIRE(python::init({"lila_agentic_tests"}));
    ops::execute("newScene", json::object());
    auto py = [](const std::string& code, json extra) {
        extra["code"] = code;
        return call("tools/call", {{"name", "execute_python"}, {"arguments", extra}})["result"];
    };
    json made = py("ops.polyCube(name='Box')", {});
    CHECK(made["isError"] == false);
    std::string text = made["content"][0]["text"];
    CHECK(text.find("added Box: 6 faces, 12 tris, 1 shell | box") != std::string::npos);

    text = py("ops.selectComponentsWhere('Box', kind='face', extreme='+y')\nops.deleteComponents()", {})["content"][0]["text"];
    CHECK(text.find("edited Box: 5 faces (was 6)") != std::string::npos);
    CHECK(text.find("OPEN 4 border edges (was 0)") != std::string::npos);
    CHECK(py("ops.selectMode('object')\nops.move('Box', by=(0, 5, 0))", {})["content"][0]["text"].get<std::string>().find("moved Box | box") != std::string::npos);
    CHECK(py("x = 1", {})["content"][0]["text"] == "(ok, no output, scene unchanged)");

    json failed = py("ops.polyCube(name='Half')\nops.polySphere(name='Ball')\nraise RuntimeError('boom')", {});
    CHECK(failed["isError"] == true);
    CHECK(failed["content"][0]["text"].get<std::string>().find("rolled back") != std::string::npos);
    CHECK(ops::execute("objExists", {{"args", {"Half"}}}) == false);
    CHECK(ops::execute("objExists", {{"args", {"Ball"}}}) == false);
    CHECK(ops::execute("objExists", {{"args", {"Box"}}}) == true);

    json kept = py("ops.polyCube(name='Kept')\nraise RuntimeError('boom')", {{"rollback", false}});
    CHECK(kept["isError"] == true);
    CHECK(kept["content"][0]["text"].get<std::string>().find("added Kept") != std::string::npos);
    CHECK(ops::execute("objExists", {{"args", {"Kept"}}}) == true);

    json cmd = call("tools/call", {{"name", "run_command"}, {"arguments", {{"name", "polyCube"}, {"args", {{"name", "Third"}}}}}})["result"];
    CHECK(cmd["content"][0]["text"].get<std::string>().find("added Third") != std::string::npos);
    CHECK(cmd["structuredContent"]["changes"][0]["name"] == "Third");

    // scope: anything changed outside it undoes the whole call.
    json scoped = py("ops.polyCube(name='Inside')\nops.polyCube(name='Stray')", {{"scope", {"Inside*"}}});
    CHECK(scoped["isError"] == true);
    CHECK(scoped["content"][0]["text"].get<std::string>().find("Changed outside scope: Stray") != std::string::npos);
    CHECK(scoped["structuredContent"]["rolledBack"] == true);
    CHECK_FALSE(ops::execute("objExists", {{"args", {"Inside"}}}).get<bool>());
    CHECK(py("ops.polyCube(name='Inside')", {{"scope", {"Inside*"}}})["isError"] == false);

    // Targets ride along on every call until they are met.
    py("ops.expect('Inside', bottom=100)", {});
    json t = py("x = 2", {});
    CHECK(t["content"][0]["text"].get<std::string>().find("targets: 0 of 1 met") != std::string::npos);
    CHECK(t["structuredContent"]["targets"][0]["ok"] == false);
    py("ops.clearTargets()", {});

    auto tool = [](const char* name, json a) { return call("tools/call", {{"name", name}, {"arguments", a}})["result"]; };
    std::string found = tool("search_docs", {{"query", "bevel the edges"}})["content"][0]["text"];
    CHECK(found.find("command polyBevel") != std::string::npos);

    json saved = tool("save_helper", {{"name", "addone"}, {"doc", "add_one(x) returns x + 1"}, {"code", "def add_one(x):\n    return x + 1"}});
    CHECK(saved["isError"] == false);
    CHECK(py("import agent_helpers.addone as h\nprint(h.add_one(41))", {})["content"][0]["text"].get<std::string>().starts_with("42"));
    CHECK(tool("read_guide", {{"topic", "helpers"}})["content"][0]["text"].get<std::string>().find("agent_helpers.addone: add_one(x) returns x + 1") !=
          std::string::npos);
    json broken = tool("save_helper", {{"name", "broken"}, {"doc", "x"}, {"code", "def f(:\n"}});
    CHECK(broken["isError"] == true);
    CHECK_FALSE(std::filesystem::exists(paths::userConfigDir() / "agent_helpers" / "broken.py"));

    std::string many = tool("list_commands", {{"filter", "poly"}})["content"][0]["text"];
    CHECK(many.find("A narrower filter or detail='full' shows flags.") != std::string::npos);
    std::string one = tool("list_commands", {{"filter", "polyBevel"}})["content"][0]["text"];
    CHECK(one.find("    ") != std::string::npos);
    std::string filtered = tool("scene_summary", {{"filter", "Insi"}})["content"][0]["text"];
    CHECK(filtered.starts_with("Inside (mesh)"));
    json fields = json::parse(tool("mesh_info", {{"mesh", "Inside"}, {"fields", {"faces", "closed"}}})["content"][0]["text"].get<std::string>());
    CHECK(fields.size() == 2);
    CHECK(fields["faces"] == 6);

    // Variants run in windowless copies; the scene here stays as it was until one is applied.
    json tried = tool("try_variants", {{"code", "ops.setAttr('Inside.scale', params['s'], 1, 1)"},
                                       {"params", {{{"s", 2}}, {{"s", 3}}}},
                                       {"measure", "ops.getAttr('Inside.scale')[0]"},
                                       {"size", 64}});
    REQUIRE(tried["isError"] == false);
    CHECK(tried["content"][0]["type"] == "image");
    const std::string lines = tried["content"][1]["text"];
    CHECK(lines.find("0: params {\"s\":2}: ran, measure 2.0") != std::string::npos);
    CHECK(lines.find("1: params {\"s\":3}: ran, measure 3.0") != std::string::npos);
    CHECK(tried["structuredContent"]["variants"].size() == 2);
    CHECK(ops::execute("getAttr", {{"args", {"Inside.scaleX"}}}).get<double>() == doctest::Approx(1.0));
    py("apply_variant(1)", {});
    CHECK(ops::execute("getAttr", {{"args", {"Inside.scaleX"}}}).get<double>() == doctest::Approx(3.0));
    python::shutdown();
}

TEST_CASE("mcp: viewport_capture returns a PNG image block from the offscreen renderer")
{
    if (!render::Renderer::get().running() && !render::Renderer::get().start())
    {
        MESSAGE("no Vulkan device: offscreen capture not exercised");
        return;
    }
    ops::execute("newScene", json::object());
    ops::execute("polyCube", {{"name", "Box"}});
    json r = call("tools/call", {{"name", "viewport_capture"}, {"arguments", {{"view", "front"}, {"width", 64}, {"height", 48}}}});
    REQUIRE(r["result"]["isError"] == false);
    json img = r["result"]["content"][0];
    CHECK(img["type"] == "image");
    CHECK(img["mimeType"] == "image/png");
    std::string png = base64Decode(img["data"].get<std::string>());
    REQUIRE(png.size() > 24);
    CHECK(png.substr(1, 3) == "PNG");
    // IHDR width and height, big endian.
    auto be32 = [&](size_t at) { return (uint8_t(png[at]) << 24) | (uint8_t(png[at + 1]) << 16) | (uint8_t(png[at + 2]) << 8) | uint8_t(png[at + 3]); };
    CHECK(be32(16) == 64);
    CHECK(be32(20) == 48);

    json sheet = call("tools/call", {{"name", "capture_turntable"}, {"arguments", {{"count", 4}, {"width", 32}, {"height", 32}}}});
    REQUIRE(sheet["result"]["isError"] == false);
    std::string sheetPng = base64Decode(sheet["result"]["content"][0]["data"].get<std::string>());
    CHECK(be32(16) == 64); // the first image is untouched
    auto be32s = [&](size_t at) { return (uint8_t(sheetPng[at]) << 24) | (uint8_t(sheetPng[at + 1]) << 16) | (uint8_t(sheetPng[at + 2]) << 8) | uint8_t(sheetPng[at + 3]); };
    CHECK(be32s(16) == 128); // four 32px tiles in a row
    CHECK(be32s(20) == 32);
    std::string caption = sheet["result"]["content"][1]["text"];
    CHECK(caption.find("yaw 90") != std::string::npos);

    json corners = call("tools/call", {{"name", "capture_turntable"}, {"arguments", {{"corners", true}, {"width", 32}, {"height", 32}}}});
    REQUIRE(corners["result"]["isError"] == false);
    CHECK(corners["result"]["content"][1]["text"].get<std::string>().find("yaw 45") != std::string::npos);
    json only = call("tools/call", {{"name", "viewport_capture"}, {"arguments", {{"objects", {"Nope"}}, {"width", 32}, {"height", 32}}}});
    CHECK(only["result"]["isError"] == true);
}

TEST_CASE("mcp: the lila-mcp stdio bridge forwards requests with the token from mcp.json")
{
    namespace fs = std::filesystem;
    server();
    fs::path dir = fs::temp_directory_path() / "lila_agentic_bridge";
    fs::create_directories(dir);
    {
        std::ofstream in(dir / "in.jsonl", std::ios::binary);
        in << json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", {{"protocolVersion", "2025-06-18"}}}}.dump() << "\n";
        in << json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}.dump() << "\n";
        in << json{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}}.dump() << "\n";
        in << json{{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"}, {"params", {{"name", "scene_summary"}, {"arguments", json::object()}}}}.dump() << "\n";
    }
#ifdef _WIN32
    fs::path exe = paths::executableDir() / "lila-mcp.exe";
    std::string cmd = "\"\"" + exe.string() + "\" < \"" + (dir / "in.jsonl").string() + "\" > \"" + (dir / "out.jsonl").string() + "\"\"";
#else
    fs::path exe = paths::executableDir() / "lila-mcp";
    std::string cmd = "'" + exe.string() + "' < '" + (dir / "in.jsonl").string() + "' > '" + (dir / "out.jsonl").string() + "'";
#endif
    REQUIRE(fs::exists(exe));
    auto run = std::async(std::launch::async, [cmd] { return std::system(cmd.c_str()); });
    while (run.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready)
        mainq::drain();
    CHECK(run.get() == 0);

    std::map<int, json> replies;
    {
        std::ifstream out(dir / "out.jsonl", std::ios::binary);
        for (std::string line; std::getline(out, line);)
        {
            json msg = json::parse(line, nullptr, false);
            REQUIRE_FALSE(msg.is_discarded());
            replies[msg["id"].get<int>()] = msg;
        }
    }
    CHECK(replies.size() == 3);
    CHECK(replies[1]["result"]["serverInfo"].is_object());
    CHECK(replies[2]["result"]["tools"].size() > 5);
    CHECK(replies[3]["result"].contains("content"));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("mcp: lila-mcp --headless runs its own windowless Lila and stops it on exit")
{
    namespace fs = std::filesystem;
    server();
    const std::string before = [] {
        std::ifstream in(paths::userConfigDir() / "mcp.json", std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }();
    fs::path dir = fs::temp_directory_path() / "lila_agentic_headless";
    fs::create_directories(dir);
    {
        std::ofstream in(dir / "in.jsonl", std::ios::binary);
        in << json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                   {"params", {{"name", "execute_python"}, {"arguments", {{"code", "print(ops.polyCube(name='Headless')[0], len(ops.ls()))"}}}}}}.dump() << "\n";
        in << json{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}}.dump() << "\n";
    }
#ifdef _WIN32
    fs::path exe = paths::executableDir() / "lila-mcp.exe";
    std::string cmd = "\"\"" + exe.string() + "\" --headless --extensions none < \"" + (dir / "in.jsonl").string() + "\" > \"" + (dir / "out.jsonl").string() + "\"\"";
#else
    fs::path exe = paths::executableDir() / "lila-mcp";
    std::string cmd = "'" + exe.string() + "' --headless --extensions none < '" + (dir / "in.jsonl").string() + "' > '" + (dir / "out.jsonl").string() + "'";
#endif
    auto run = std::async(std::launch::async, [cmd] { return std::system(cmd.c_str()); });
    while (run.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready)
        mainq::drain();
    CHECK(run.get() == 0);
    std::map<int, json> replies;
    std::ifstream out(dir / "out.jsonl", std::ios::binary);
    for (std::string line; std::getline(out, line);)
        if (json msg = json::parse(line, nullptr, false); msg.is_object() && msg.contains("id"))
            replies[msg["id"].get<int>()] = msg;
    REQUIRE(replies.contains(1));
    json reply = replies[1];
    REQUIRE(reply.contains("result"));
    // The image tools come with it, so a headless agent can look at its work.
    REQUIRE(replies.contains(2));
    std::set<std::string> tools;
    for (const json& t : replies[2]["result"]["tools"])
        tools.insert(t["name"].get<std::string>());
    CHECK(tools.contains("viewport_capture"));
    CHECK(tools.contains("capture_turntable"));
    // A scene of its own: this process's scene has no Headless.
    CHECK(reply["result"]["content"][0]["text"].get<std::string>().starts_with("Headless"));
    CHECK_FALSE(ops::execute("objExists", {{"args", {"Headless"}}}).get<bool>());
    std::ifstream after(paths::userConfigDir() / "mcp.json", std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(after), {}) == before);
    out.close();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("mcp: LILA_MCP_LOG records each tool call")
{
    namespace fs = std::filesystem;
    const fs::path log = fs::temp_directory_path() / "lila_agentic_calls.jsonl";
    std::error_code ec;
    fs::remove(log, ec);
#ifdef _WIN32
    _putenv_s("LILA_MCP_LOG", log.string().c_str());
#else
    setenv("LILA_MCP_LOG", log.string().c_str(), 1);
#endif
    call("tools/call", {{"name", "scene_summary"}, {"arguments", json::object()}});
    call("tools/call", {{"name", "mesh_info"}, {"arguments", {{"mesh", "Nope"}}}});
#ifdef _WIN32
    _putenv_s("LILA_MCP_LOG", "");
#else
    unsetenv("LILA_MCP_LOG");
#endif
    std::ifstream in(log);
    std::vector<json> rows;
    for (std::string line; std::getline(in, line);)
        rows.push_back(json::parse(line));
    REQUIRE(rows.size() == 2);
    CHECK(rows[0]["tool"] == "scene_summary");
    CHECK(rows[0]["replyChars"].get<int>() > 0);
    CHECK(rows[1]["isError"] == true);
    in.close();
    fs::remove(log, ec);
}

TEST_CASE("mcp: reference_image puts a picture on an image plane at real scale")
{
    namespace fs = std::filesystem;
    ops::execute("newScene", json::object());
    fs::path png;
    for (const auto& e : fs::directory_iterator(paths::resourcesDir() / "matcaps"))
        if (e.path().extension() == ".png")
        {
            png = e.path();
            break;
        }
    REQUIRE_FALSE(png.empty());
    json r = call("tools/call", {{"name", "reference_image"}, {"arguments", {{"path", png.generic_string()}, {"camera", "side"}, {"width", 421}}}})["result"];
    REQUIRE(r["isError"] == false);
    CHECK(r["content"][0]["text"].get<std::string>().find("behind the side view, 421 cm wide") != std::string::npos);
    CHECK(ops::execute("getAttr", {{"args", {"imagePlane.width"}}}).get<double>() == doctest::Approx(421.0));
    json bad = call("tools/call", {{"name", "reference_image"}, {"arguments", {{"url", "ftp://example.com/x.png"}}}})["result"];
    CHECK(bad["isError"] == true);
    json missing = call("tools/call", {{"name", "reference_image"}, {"arguments", {{"path", "C:/nope/none.png"}}}})["result"];
    CHECK(missing["isError"] == true);
}
