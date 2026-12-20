#include "mcp/McpServer.h"
#include "mcp/AgentHelpers.h"
#include "mcp/SceneDelta.h"
#include "scene/Targets.h"

#include "ops/Command.h"
#include "ops/Undo.h"
#include "core/Log.h"
#include "python/Python.h"
#include "geo/Mesh.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Transform.h"

namespace lila::mcp
{
namespace
{
/** Log output emitted while fn runs, as text. */
template <class F> std::string capture(F&& fn, bool& ok)
{
    uint64_t start = log::since(0, 1).empty() ? 0 : log::since(0, 1).back().seq;
    ok = fn();
    std::string out;
    for (const LogEntry& e : log::since(start, 5000))
    {
        if (e.level == LogLevel::Output || e.level == LogLevel::Echo)
            out += e.text;
        // Commands' info chatter would cost the agent tokens on every call; get_log still has it.
        else if (e.level >= LogLevel::Warning)
            out += std::string("[") + log::levelName(e.level) + "] " + e.text + "\n";
    }
    return out;
}

/** Undoes every step pushed since the newest one was `start`, so a failed script leaves nothing half-built. */
bool rollBack(uint64_t start)
{
    UndoStack& undo = UndoStack::get();
    bool any = false;
    while (undo.chunkDepth() == 0 && undo.canUndo() && undo.newestId() > start && undo.undo())
        any = true;
    if (any)
        undo.flushFuture();
    return any;
}

/** Whether a node path is the pattern's node or under it: any component, or the path up to it, matches the wildcard. */
bool inScope(const std::string& path, const std::string& pattern)
{
    auto wild = [](std::string_view p, std::string_view t) {
        size_t pi = 0, ti = 0, star = std::string::npos, mark = 0;
        while (ti < t.size())
        {
            if (pi < p.size() && (p[pi] == '?' || p[pi] == t[ti]))
                ++pi, ++ti;
            else if (pi < p.size() && p[pi] == '*')
                star = pi++, mark = ti;
            else if (star != std::string::npos)
                pi = star + 1, ti = ++mark;
            else
                return false;
        }
        while (pi < p.size() && p[pi] == '*')
            ++pi;
        return pi == p.size();
    };
    const std::string_view pat = std::string_view(pattern).starts_with('|') ? std::string_view(pattern).substr(1) : std::string_view(pattern);
    std::string_view rest = std::string_view(path).starts_with('|') ? std::string_view(path).substr(1) : std::string_view(path);
    for (size_t end = 0; end != std::string_view::npos;)
    {
        end = rest.find('|', end ? end + 1 : 0);
        const std::string_view prefix = rest.substr(0, end);
        const size_t lastBar = prefix.rfind('|');
        const std::string_view leaf = lastBar == std::string_view::npos ? prefix : prefix.substr(lastBar + 1);
        if (wild(pat, prefix) || wild(pat, leaf))
            return true;
    }
    return false;
}

/** The touched paths no scope pattern covers, without repeats. */
std::vector<std::string> outsideScope(const std::vector<std::string>& touched, const json& scope)
{
    std::vector<std::string> out;
    for (const std::string& path : touched)
    {
        bool covered = false;
        for (const json& p : scope)
            covered |= p.is_string() && inScope(path, p.get<std::string>());
        if (!covered && std::find(out.begin(), out.end(), path) == out.end())
            out.push_back(path);
    }
    return out;
}

std::string fmtVec(const json& v)
{
    return std::format("[{:.4g}, {:.4g}, {:.4g}]", v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
}

void describe(scene::Graph& g, scene::NodeId id, int depth, std::string& out, bool full = true)
{
    scene::Node* n = g.node(id);
    if (!full)
    {
        out += std::string(depth * 2, ' ') + n->name() + " (" + n->type().name + ")";
        if (n->type().isA("mesh"))
            if (scene::MeshPtr m = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh))
                out += std::format(" {} faces", m->numFaces());
        if (!n->as<bool>(scene::Transform::kVisibility))
            out += " hidden";
        if (g.isSelected(id))
            out += " *selected*";
        out += "\n";
        for (scene::NodeId c : g.children(id))
            describe(g, c, depth + 1, out, false);
        return;
    }
    glm::dvec3 t = n->as<glm::dvec3>(scene::Transform::kTranslate);
    glm::dvec3 r = n->as<glm::dvec3>(scene::Transform::kRotate);
    glm::dvec3 sc = n->as<glm::dvec3>(scene::Transform::kScale);
    out += std::string(depth * 2, ' ') + n->name() + " (" + n->type().name + ")";
    if (std::string path = n->path(); path != n->name())
        out += " path=" + path;
    if (t != glm::dvec3(0.0))
        out += std::format(" t=[{:.4g}, {:.4g}, {:.4g}]", t.x, t.y, t.z);
    if (r != glm::dvec3(0.0))
        out += std::format(" r=[{:.4g}, {:.4g}, {:.4g}]", r.x, r.y, r.z);
    if (sc != glm::dvec3(1.0))
        out += std::format(" s=[{:.4g}, {:.4g}, {:.4g}]", sc.x, sc.y, sc.z);
    if (!n->as<bool>(scene::Transform::kVisibility))
        out += " hidden";
    if (g.isSelected(id))
        out += " *selected*";
    if (n->type().isA("mesh"))
    {
        json s = ops::execute("meshInfo", {{"args", {n->path()}}});
        out += std::format("\n{}  mesh: {} faces ({} quads, {} tris, {} ngons), {} triangles, {} points", std::string(depth * 2, ' '),
                           s["faces"].get<int>(), s.value("quads", 0), s.value("triFaces", 0), s.value("ngons", 0), s["triangles"].get<int>(),
                           s["points"].get<int>());
        if (s.contains("worldBoundsMin"))
            out += " | world bounds " + fmtVec(s["worldBoundsMin"]) + " to " + fmtVec(s["worldBoundsMax"]);
        out += " | symmetry " + s.value("symmetry", std::string("off"));
        if (s.value("smoothPreview", 0) > 0)
            out += " | smooth preview " + std::to_string(s.value("smoothPreview", 0));
        if (!s.value("closed", true) && !n->type().isA("lattice"))
            out += std::format(" | OPEN: {} border edges, {} non-manifold", s.value("borderEdges", 0), s.value("nonManifoldEdges", 0));
        if (s.value("shells", 1) > 1)
            out += " | " + std::to_string(s.value("shells", 1)) + " shells";
        if (s.contains("modifiers") && !s["modifiers"].empty())
        {
            out += " | modifiers:";
            for (const json& m : s["modifiers"])
                out += " " + m.get<std::string>();
        }
        if (s.contains("materialSlots") && !s["materialSlots"].empty())
        {
            out += " | materials:";
            for (const json& m : s["materialSlots"])
                out += " " + m.get<std::string>();
        }
    }
    out += "\n";
    for (scene::NodeId c : g.children(id))
        describe(g, c, depth + 1, out, true);
}
} // namespace

void registerBuiltinTools()
{
    Server& s = Server::get();

    s.addTool({
        .name = "execute_python",
        .description = "Run Python in Lila's interpreter (__main__, persistent between calls). `lila` and `ops` are "
                       "pre-imported. Returns printed output, warnings, errors and the value of a trailing expression, then the "
                       "scene changes (nodes added, removed or moved, each edited mesh's faces, shells, open borders and "
                       "non-manifold edges with what they were) and any targets set with expect() that are off. Put a whole "
                       "modeling stage (many commands) in one call and print only what you need. If the script raises, its "
                       "undoable edits are undone, so fix it and run it whole again. rollback=false keeps them. scope= limits "
                       "what the call may change.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"code", {{"type", "string"}, {"description", "Python source"}}},
                          {"rollback", {{"type", "boolean"}, {"description", "Undo the script's edits if it raises (default true)."}}},
                          {"scope", {{"type", "array"},
                                     {"items", {{"type", "string"}}},
                                     {"description", "Names or wildcards (Crate*, |Table) of the objects this call may add, change or "
                                                     "remove, children included. Anything else changed undoes the whole call."}}}}},
                        {"required", {"code"}}},
        .run = [](const json& args) {
            std::string code = args.value("code", "");
            ensureHelperPath();
            SceneDelta delta;
            UndoStack& undo = UndoStack::get();
            const uint64_t start = undo.newestId();
            bool ok = false;
            std::string out = capture([&] { return python::run(code, "<mcp>").ok; }, ok);
            SceneDelta::Report changes = delta.report();
            json structured = {{"ok", ok}, {"changes", changes.changes}};
            if (!ok)
            {
                if (args.value("rollback", true) && rollBack(start))
                {
                    out += "(rolled back: the scene is as it was before this call)\n";
                    structured["rolledBack"] = true;
                }
                else
                    out += changes.text;
                setStructuredResult(structured);
                throw std::runtime_error(out.empty() ? "failed" : out);
            }
            if (args.contains("scope") && args["scope"].is_array())
            {
                std::vector<std::string> outside = outsideScope(changes.touched, args["scope"]);
                if (!outside.empty())
                {
                    rollBack(start);
                    std::string names;
                    for (size_t i = 0; i < outside.size() && i < 8; ++i)
                        names += (i ? ", " : "") + outside[i];
                    structured["ok"] = false;
                    structured["rolledBack"] = true;
                    structured["outsideScope"] = outside;
                    setStructuredResult(structured);
                    throw std::runtime_error(out + "Changed outside scope: " + names + (outside.size() > 8 ? ", ..." : "") +
                                             ". Rolled back: the scene is as it was before this call.");
                }
            }
            out += changes.text;
            out += scene::targets::summary();
            if (json t = scene::targets::check(); !t.empty())
                structured["targets"] = t;
            setStructuredResult(structured);
            return out.empty() ? std::string("(ok, no output, scene unchanged)") : out;
        },
    });

    s.addTool({
        .name = "run_command",
        .description = "Run one Lila command by name. `args` is {\"args\": [positional...], flag: value}. Returns its result, then "
                       "the scene changes and targets as execute_python does.",
        .inputSchema = {{"type", "object"},
                        {"properties", {{"name", {{"type", "string"}}}, {"args", {{"type", "object"}}}}},
                        {"required", {"name"}}},
        .run = [](const json& args) {
            SceneDelta delta;
            json result = ops::execute(args.value("name", ""), args.value("args", json::object()), CallSource::UI);
            std::string out = result.dump(2);
            SceneDelta::Report changes = delta.report();
            if (!changes.text.empty())
                out += "\n" + changes.text;
            out += scene::targets::summary();
            setStructuredResult({{"ok", true}, {"result", result}, {"changes", changes.changes}});
            return out;
        },
    });

    s.addTool({
        .name = "list_commands",
        .description = "Lila commands whose name contains `filter`. Up to 6 matches come with their docs and flags; more come as "
                       "names and summaries unless detail='full'. search_docs finds commands by what they do.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"filter", {{"type", "string"}}},
                          {"detail", {{"type", "string"}, {"enum", {"concise", "full"}}}}}}},
        .run = [](const json& args) {
            std::string filter = args.value("filter", "");
            std::vector<const CommandDef*> found;
            for (const CommandDef* d : ops::all())
                if (filter.empty() || d->name.find(filter) != std::string::npos)
                    found.push_back(d);
            const bool full = args.value("detail", found.size() <= 6 ? "full" : "concise") == "full";
            std::string out;
            // Past a page of matches even one line each costs more than it helps: names only, and a pointer to search.
            if (!args.contains("detail") && found.size() > 60)
            {
                for (const CommandDef* d : found)
                    out += (out.empty() ? "" : ", ") + d->name;
                return out + std::format("\n({} commands. search_docs finds them by what they do, and a narrower filter shows docs.)\n", found.size());
            }
            for (const CommandDef* d : found)
            {
                const std::string signature = d->name + (d->positionalDoc.empty() ? "" : "(" + d->positionalDoc + ")");
                if (!full)
                {
                    const size_t stop = d->doc.find(". ");
                    out += signature + ": " + (stop == std::string::npos ? d->doc.substr(0, d->doc.find('\n')) : d->doc.substr(0, stop + 1)) + "\n";
                    continue;
                }
                out += signature + ": " + d->doc + "\n";
                for (const FlagDef& f : d->flags)
                    out += "    " + f.name + (f.shortName.empty() ? "" : "/" + f.shortName) + "  " + f.doc + "\n";
            }
            if (!full && !args.contains("detail"))
                out += std::format("({} commands. A narrower filter or detail='full' shows flags.)\n", found.size());
            return out;
        },
    });

    s.addTool({
        .name = "get_log",
        .description = "Recent log lines (info, warnings, errors, script output). `since` is a sequence number from a "
                       "previous call. The reply ends with the latest one.",
        .inputSchema = {{"type", "object"},
                        {"properties", {{"since", {{"type", "integer"}}}, {"max", {{"type", "integer"}}}}}},
        .run = [](const json& args) {
            auto entries = log::since(args.value("since", uint64_t(0)), args.value("max", size_t(200)));
            std::string out;
            uint64_t last = 0;
            for (const LogEntry& e : entries)
            {
                out += std::string("[") + log::levelName(e.level) + "] " + e.text + (e.text.ends_with('\n') ? "" : "\n");
                last = e.seq;
            }
            return out + "(last seq " + std::to_string(last) + ")";
        },
    });

    s.addTool({
        .name = "scene_summary",
        .description = "The scene at a glance. It lists the transform hierarchy with types, non-default translate/rotate/scale, visibility "
                       "and selection. Each mesh has its face/quad/tri/ngon and triangle counts, world bounding box, symmetry and smooth "
                       "preview. It also has its open borders, shells, modifiers and materials. Last are the component mode and selection. "
                       "Scenes with more than 20 meshes come back as names and face counts unless detail='full'. root= or filter= "
                       "narrow it.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"detail", {{"type", "string"}, {"enum", {"concise", "full"}}, {"description", "Default: full up to 20 meshes."}}},
                          {"root", {{"type", "string"}, {"description", "Only this node and what is under it."}}},
                          {"filter", {{"type", "string"}, {"description", "Only nodes whose name contains this, as a flat list."}}}}}},
        .run = [](const json& args) {
            scene::Graph& g = scene::Graph::current();
            g.evaluate();
            std::vector<scene::NodeId> starts;
            if (std::string root = args.value("root", ""); !root.empty())
            {
                scene::Node* n = g.find(root);
                if (!n)
                    throw std::runtime_error("no node named '" + root + "'");
                starts.push_back(n->id());
            }
            else
                starts = g.roots();
            size_t meshes = 0;
            std::vector<scene::NodeId> stack(starts.begin(), starts.end()), matches;
            const std::string filter = args.value("filter", "");
            while (!stack.empty())
            {
                scene::NodeId id = stack.back();
                stack.pop_back();
                scene::Node* n = g.node(id);
                meshes += n->type().isA("mesh");
                if (!filter.empty() && n->name().find(filter) != std::string::npos)
                    matches.push_back(id);
                for (scene::NodeId c : g.children(id))
                    stack.push_back(c);
            }
            const std::string detail = args.value("detail", meshes > 20 ? "concise" : "full");
            std::string out;
            if (!filter.empty())
                for (scene::NodeId id : matches)
                {
                    std::string one;
                    describe(g, id, 0, one, detail == "full");
                    // A match's own line, without its children.
                    out += one.substr(0, one.find('\n', detail == "full" && g.node(id)->type().isA("mesh") ? one.find('\n') + 1 : 0) + 1);
                }
            else
                for (scene::NodeId id : starts)
                    describe(g, id, 0, out, detail == "full");
            if (out.empty())
                out = filter.empty() ? "(empty scene)\n" : "(no node matches)\n";
            if (detail != "full" && !args.contains("detail"))
                out += std::format("({} meshes: names and face counts only. detail='full', root= or filter= for more.)\n", meshes);
            out += "component mode: " + ops::execute("selectMode", json::object()).get<std::string>();
            json sel = ops::execute("componentSelection", json::object());
            for (auto& [mesh, kinds] : sel.items())
                for (auto& [kind, ids] : kinds.items())
                    out += std::format("\n  {} selected {}: {}", mesh, kind, ids.size() > 40 ? std::to_string(ids.size()) + " ids" : ids.dump());
            return out;
        },
    });

    s.addTool({
        .name = "mesh_info",
        .description = "Topology and health of one mesh: points, edges, faces, triangles and tri/quad/ngon face counts. It also has "
                       "open border edges and loops, non-manifold edges, shells, closed, bounds, symmetry, modifiers and material "
                       "slots. Check this after edits. A clean low-poly prop is closed, single-shell (unless intended) and mostly quads.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"mesh", {{"type", "string"}, {"description", "Mesh name (default: the selected one)."}}},
                          {"fields", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Keys to keep, e.g. [\"faces\", \"closed\"]."}}}}}},
        .run = [](const json& args) {
            json call = json::object();
            if (args.contains("mesh") && args["mesh"].is_string())
                call["args"] = {args["mesh"]};
            json info = ops::execute("meshInfo", call);
            if (args.contains("fields") && args["fields"].is_array())
            {
                json kept = json::object();
                for (const json& k : args["fields"])
                    if (k.is_string() && info.contains(k.get<std::string>()))
                        kept[k.get<std::string>()] = info[k.get<std::string>()];
                info = std::move(kept);
            }
            return info.dump();
        },
    });

    s.addTool({
        .name = "mesh_check",
        .description = "Pass/fail validation of a model in a few lines. It checks connected shells (each with its world box, largest first), "
                       "open borders, non-manifold edges/vertices and zero-area faces. It also gives counts, symmetry drift, and how to "
                       "fix each issue. Run it after each block of edits and before reporting done. A character should be ONE shell, closed and manifold.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"mesh", {{"type", "string"}, {"description", "Mesh name (default: the selected one)."}}},
                          {"expect_shells", {{"type", "integer"}, {"description", "Connected parts expected (default 1, 0 skips)."}}},
                          {"max_triangles", {{"type", "integer"}, {"description", "Triangle budget."}}}}}},
        .run = [](const json& args) {
            json call = json::object();
            if (args.contains("mesh") && args["mesh"].is_string())
                call["args"] = {args["mesh"]};
            if (args.contains("expect_shells"))
                call["expectShells"] = args["expect_shells"];
            if (args.contains("max_triangles"))
                call["maxTriangles"] = args["max_triangles"];
            json r = ops::execute("meshCheck", call);
            std::string out = std::format("{}: {} | {} faces ({} quads, {} tris, {} ngons), {} triangles | {} shell{} | box {}\n",
                                          r["mesh"].get<std::string>(), r["ok"].get<bool>() ? "OK" : "PROBLEMS", r["faces"].get<int64_t>(),
                                          r["quads"].get<int64_t>(), r["tris"].get<int64_t>(), r["ngons"].get<int64_t>(),
                                          r["triangles"].get<int64_t>(), r["shells"].get<int64_t>(), r["shells"].get<int64_t>() == 1 ? "" : "s",
                                          r["box"].dump());
            if (r["shells"].get<int64_t>() > 1)
                for (size_t i = 0; i < r["shellList"].size(); ++i)
                    out += std::format("  shell {}: {} faces, box {}\n", i, r["shellList"][i]["faces"].get<int64_t>(), r["shellList"][i]["box"].dump());
            if (r.contains("symmetry"))
                out += std::format("  symmetry {}: max drift {:.3g} cm, {} unmatched\n", r["symmetry"]["axis"].get<std::string>(),
                                   r["symmetry"]["maxAsymmetry"].get<double>(), r["symmetry"]["unmatched"].get<int64_t>());
            for (const json& i : r["issues"])
                out += "  ISSUE: " + i.get<std::string>() + "\n";
            for (const json& i : r.value("notes", json::array()))
                out += "  note: " + i.get<std::string>() + "\n";
            return out;
        },
    });
}
} // namespace lila::mcp
