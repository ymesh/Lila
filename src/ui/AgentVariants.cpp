// try_variants: one script run with several parameter sets, each in its own windowless Lila on a copy of the scene, at
// the same time. The agent gets one contact sheet and a line per variant, then keeps one with apply_variant(i).

#include "ui/AgentVariants.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/PrefStore.h"
#include "core/Profile.h"
#include "extensions/ExtensionManager.h"
#include "io/SceneFile.h"
#include "mcp/McpServer.h"
#include "python/Python.h"
#include "scene/Targets.h"
#include "ui/AgentCapture.h"

#include <QImage>
#include <QProcess>
#include <QStringList>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>

namespace lila::ui::variants
{
namespace
{
namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr int kMaxVariants = 6;

/** Runs in each worker: sets the targets, runs the code with its params, measures, captures. */
constexpr const char* kWorker = R"PY(import json, sys, traceback
import lila
import lila.ops as ops

job = json.load(open(sys.argv[1], encoding="utf-8"))
res = {"ok": True, "error": ""}
for t in job["targets"]:
    t = dict(t)
    name, obj = t.pop("name"), t.pop("object")
    ops.expect(obj, name=name, **t)
ns = {"lila": lila, "ops": ops, "cmds": ops, "params": job["params"], "__name__": "__main__"}
try:
    exec(compile(job["code"], "<variant>", "exec"), ns)
except Exception as e:
    res["ok"] = False
    res["error"] = "".join(traceback.format_exception_only(type(e), e)).strip()
res["targets"] = ops.checkTargets()
if job.get("measure"):
    try:
        res["measure"] = repr(eval(job["measure"], ns))
    except Exception as e:
        res["measure"] = "error: " + repr(e)
cap = {"path": job["png"], "width": job["size"], "height": job["size"], "display": "shaded", "view": job["view"]}
if job.get("objects"):
    cap["objects"] = job["objects"]
try:
    ops.captureView(**cap)
except Exception as e:
    res["captureError"] = repr(e)
json.dump(res, open(job["out"], "w", encoding="utf-8"))
)PY";

fs::path lilabatchPath()
{
#ifdef _WIN32
    return paths::executableDir() / "lilabatch.exe";
#else
    return paths::executableDir() / "lilabatch";
#endif
}

/** The workers load what this Lila has loaded, so the scene's extension nodes and commands are there too. */
QStringList extensionArgs()
{
    std::string names;
    for (const std::string& n : extensions::ExtensionManager::get().loaded())
        names += (names.empty() ? "" : ",") + n;
    return {"--extensions", QString::fromStdString(names.empty() ? "none" : names)};
}

std::string pyQuote(const std::string& s) { return json(s).dump(); }

std::string targetsLine(const json& targets)
{
    if (!targets.is_array() || targets.empty())
        return {};
    size_t met = 0;
    std::string off;
    for (const json& t : targets)
    {
        if (t.value("ok", false))
        {
            ++met;
            continue;
        }
        off += "; " + t.value("name", std::string()) + ": ";
        for (size_t i = 0; i < t["failures"].size(); ++i)
            off += (i ? ", " : "") + t["failures"][i].get<std::string>();
    }
    return std::format(", targets {} of {} met{}", met, targets.size(), off);
}

json tryVariants(const json& args)
{
    LILA_ZONE();

    if (!PrefStore::get().value<bool>("general", "/mcp/variants", true))
        throw std::runtime_error("try_variants is turned off in this Lila (prefs /mcp/variants)");
    const std::string code = args.value("code", "");
    const json params = args.value("params", json::array());
    if (code.empty() || !params.is_array() || params.size() < 2)
        throw std::runtime_error("give code and at least two params dicts");
    if (params.size() > size_t(kMaxVariants))
        throw std::runtime_error(std::format("at most {} variants at once", kMaxVariants));
    const int size = std::clamp(args.value("size", 256), 64, 512);
    const std::string view = args.value("view", std::string("persp"));

    const fs::path dir = fs::temp_directory_path() / std::format("lila-variants-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    fs::create_directories(dir);
    const fs::path scene = dir / "scene.lila";
    io::saveCopy(scene);
    std::ofstream(dir / "worker.py", std::ios::binary) << kWorker;

    const json targets = scene::targets::all();
    std::vector<std::unique_ptr<QProcess>> workers;
    for (size_t i = 0; i < params.size(); ++i)
    {
        json job = {{"code", code},
                    {"params", params[i]},
                    {"targets", targets},
                    {"measure", args.value("measure", std::string())},
                    {"view", view},
                    {"size", size},
                    {"objects", args.value("objects", json::array())},
                    {"png", paths::toUtf8(dir / std::format("v{}.png", i))},
                    {"out", paths::toUtf8(dir / std::format("v{}.json", i))}};
        const fs::path jobFile = dir / std::format("v{}.job.json", i);
        std::ofstream(jobFile, std::ios::binary) << job.dump();
        auto p = std::make_unique<QProcess>();
        QStringList argv{"--quiet"};
        argv << extensionArgs() << QString::fromStdString(paths::toUtf8(scene)) << "--batch"
             << QString::fromStdString(paths::toUtf8(dir / "worker.py")) << QString::fromStdString(paths::toUtf8(jobFile));
        p->setProcessChannelMode(QProcess::MergedChannels);
        p->start(QString::fromStdString(paths::toUtf8(lilabatchPath())), argv);
        workers.push_back(std::move(p));
    }

    std::vector<QImage> tiles;
    std::string lines;
    json structured = json::array();
    for (size_t i = 0; i < workers.size(); ++i)
    {
        QProcess& p = *workers[i];
        if (!p.waitForFinished(180000))
            p.kill();
        json res;
        std::ifstream in(dir / std::format("v{}.json", i), std::ios::binary);
        if (in)
            res = json::parse(in, nullptr, false);
        if (!res.is_object())
            res = {{"ok", false}, {"error", "the worker stopped before reporting: " + p.readAll().right(400).toStdString()}};
        QImage tile(QString::fromStdString(paths::toUtf8(dir / std::format("v{}.png", i))));
        if (tile.isNull())
        {
            tile = QImage(size, size, QImage::Format_RGB32);
            tile.fill(Qt::black);
        }
        tiles.push_back(tile);
        std::string line = std::format("{}: params {}: {}", i, params[i].dump(), res.value("ok", false) ? "ran" : "FAILED " + res.value("error", std::string()));
        line += targetsLine(res.value("targets", json::array()));
        if (res.contains("measure"))
            line += ", measure " + res["measure"].get<std::string>();
        if (res.contains("captureError"))
            line += ", no picture: " + res["captureError"].get<std::string>();
        lines += line + "\n";
        res["params"] = params[i];
        structured.push_back(std::move(res));
    }
    std::error_code ec;
    fs::remove_all(dir, ec);

    // apply_variant(i) in execute_python runs the kept one in this scene, with rollback and the usual report.
    python::run("_lila_variants = {'code': " + pyQuote(code) + ", 'params': __import__('json').loads(" + pyQuote(params.dump()) + ")}\n"
                "def apply_variant(i):\n"
                "    exec(compile(_lila_variants['code'], '<variant>', 'exec'), {**globals(), 'params': _lila_variants['params'][i]})\n",
                "<try_variants>");

    const QImage sheet = capture::tile(tiles, int(tiles.size()) <= 3 ? int(tiles.size()) : (int(tiles.size()) + 1) / 2);
    mcp::setStructuredResult({{"variants", structured}});
    json content = capture::imageResult(sheet, "");
    content[1]["text"] = std::format("Tiles left to right, top to bottom, {} view. Your scene is unchanged.\n{}"
                                     "To keep one, run execute_python with apply_variant(<number>).",
                                     view, lines);
    return content;
}
} // namespace

void registerMcpTools()
{
    if (!PrefStore::get().value<bool>("general", "/mcp/variants", true))
        return;
    mcp::Server::get().addTool({
        .name = "try_variants",
        .description = "Run one script with up to 6 parameter sets at the same time. Each runs on a copy of the scene in its own "
                       "windowless Lila, and you get back one picture with a tile per variant and a line each with its errors and targets. "
                       "Your scene is not changed until you keep one with apply_variant(i) in execute_python. Use it when you are unsure "
                       "between a few choices, such as proportions or a layout, instead of trying them one call at a time.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"code", {{"type", "string"}, {"description", "Python run for each variant, reading its values from `params`."}}},
                          {"params", {{"type", "array"}, {"items", {{"type", "object"}}}, {"description", "2 to 6 dicts, one per variant."}}},
                          {"measure", {{"type", "string"}, {"description", "Python expression evaluated after each run and reported, e.g. ops.meshCheck('Crate')['faces']."}}},
                          {"view", {{"type", "string"}, {"description", "View for the tiles (default persp): front, right, top, persp..."}}},
                          {"objects", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Show and frame only these."}}},
                          {"size", {{"type", "integer"}, {"description", "Tile pixels (default 256)."}}}}},
                        {"required", {"code", "params"}}},
        .runContent = [](const json& args) { return tryVariants(args); },
    });
}
} // namespace lila::ui::variants
