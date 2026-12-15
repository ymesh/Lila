// Plume to Unreal: the frames as an animated Sparse Volume Texture on a Heterogeneous Volume, a ray-marched box, or a flipbook.

#include "Plume.h"

#include <lila/Command.h>
#include <lila/Graph.h>
#include <lila/Log.h>
#include <lila/Paths.h>
#include <lila/Tasks.h>
#include <lila/Transform.h>
#include <lila/UnrealLink.h>

#include <algorithm>

using namespace lila;
using namespace lila::scene;

namespace plume
{
namespace
{
json ueVec(const glm::dvec3& v)
{
    const math::Vector u = math::toUnreal(math::Vector(v));
    return json::array({u.x, u.y, u.z});
}
json rgb(const glm::vec3& v) { return json::array({v.x, v.y, v.z}); }

std::shared_ptr<link::RpcClient> connectedClient(const std::string& command)
{
    try
    {
        link::Link::get().ensureConnected();
    }
    catch (const std::exception& e)
    {
        throw CommandError(command + ": Unreal is not connected (" + e.what() + ")");
    }
    const json features = link::Link::get().status().value("features", json::array());
    if (std::find(features.begin(), features.end(), json("plume")) == features.end())
        throw CommandError(command + ": the LilaLink plugin predates Plume. Update it with File > Install LilaLink in Project...");
    std::shared_ptr<link::RpcClient> client = link::Link::get().client();
    if (!client)
        throw CommandError(command + ": Unreal is not connected");
    return client;
}

json send(const std::string& command, const char* method, const json& params, size_t count)
{
    std::shared_ptr<link::RpcClient> client = connectedClient(command);
    link::RpcResult r = client->call(method, params, link::placementTimeoutMs(count));
    if (!r.ok)
        throw CommandError(command + ": " + r.error);
    if (r.result.contains("warnings"))
        for (const json& w : r.result["warnings"])
            log::warn("{}: {}", command, w.is_string() ? w.get<std::string>() : w.dump());
    return r.result;
}

/** Whether a volume goes as a box: asked for, or "auto" in a project that can't draw Heterogeneous Volumes, which the log says. */
bool sendsBox(const std::string& command, const std::string& type)
{
    if (type == "heterogeneous")
        return false;
    const json features = link::Link::get().status().value("features", json::array());
    const bool canBox = std::find(features.begin(), features.end(), json("plumeBox")) != features.end();
    if (type == "box")
    {
        if (!canBox)
            throw CommandError(command + ": the LilaLink plugin predates boxes. Update it with File > Install LilaLink in Project...");
        return true;
    }
    if (!canBox)
        return false;
    const link::RpcResult r = connectedClient(command)->call("plumeSupport", json::object(), 10000);
    if (!r.ok || r.result.value("heterogeneousVolumes", true))
        return false;
    log::info("{}: sending a box, since {}", command, r.result.value("reason", std::string()));
    return true;
}

NodeId domainNamed(Graph& g, const Args& a, const char* command)
{
    for (const std::string& name : a.objects())
        if (Node* n = g.find(name); n && isDomain(*n))
            return n->id();
    throw CommandError(std::string(command) + ": select or name a Plume domain");
}
} // namespace

void registerLink(ext::Context& ctx)
{
    using T = ArgType;
    ctx.registerCommand({
        .name = "unrealSendPlume",
        .doc = "Send a Plume domain's frames to the connected Unreal level as a volume: an animated Sparse Volume Texture on a "
               "Heterogeneous Volume (MF_LilaPlume, M_LilaPlume), or a box that ray marches the frames itself (MF_LilaPlumeBox, "
               "M_LilaPlumeBox, a LilaPlumeVolume actor), which works with forward shading. Simulates as needed.",
        .positionalDoc = "domain (default the selection)",
        .flags = {{"start", "s", T::Int, nullptr, "First frame. Default is the domain's start frame."},
                  {"end", "e", T::Int, nullptr, "Last frame. Default start + 59."},
                  {"volumeType", "vt", T::String, "auto", "How Unreal draws it. Auto sends a box when the project can't draw Heterogeneous Volumes.",
                   {"auto", "heterogeneous", "box"}},
                  {"resolution", "res", T::Int, 64, "Box: voxels along its longest side. Memory grows with its cube.", {}, {}, 8.0, 256.0},
                  {"folder", "f", T::String, "/Game/Lila/Plume", "Content folder."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const NodeId id = domainNamed(g, a, "unrealSendPlume");
            connectedClient("unrealSendPlume");
            const bool box = sendsBox("unrealSendPlume", a.get<std::string>("volumeType", "auto"));
            // A transform set a moment ago reaches the world matrix only when the graph evaluates.
            g.evaluate();
            const Node& n = *g.node(id);
            const glm::dmat4 world = n.as<glm::dmat4>(Transform::kWorldMatrix);
            const int64_t start = a.has("start") ? a.get<int64_t>("start") : whole(n, "startFrame");
            const int64_t end = a.has("end") ? a.get<int64_t>("end") : start + 59;
            if (end < start)
                throw CommandError("unrealSendPlume: the end frame is before the start frame");
            const std::filesystem::path dir = link::cacheDir() / "plume" / n.name();
            // Every frame lies on one lattice of voxels; a file sequence's is its first frame's.
            glm::dmat4 lattice(0.0);
            bool found = false;
            glm::ivec3 hi(1);
            json files = json::array();
            std::vector<std::shared_ptr<const Frame>> frames;
            progress::Scope scope("Plume to Unreal", double(end - start + 1) * 2.0);
            for (int64_t f = start; f <= end; ++f)
            {
                progress::checkCancel();
                std::shared_ptr<const Frame> frame = frameAt(g, id, f);
                if (!frame)
                    throw CommandError("unrealSendPlume: frame " + std::to_string(f) + " has nothing: check the start frame and the cache files");
                if (frame->voxels() > 0)
                {
                    if (found && frame->lattice() != lattice)
                        throw CommandError("unrealSendPlume: frame " + std::to_string(f) + "'s file has a different voxel grid from the first");
                    lattice = frame->lattice();
                    found = true;
                    hi = glm::max(hi, frame->indexToDomain ? frame->lo + frame->size : frame->dims);
                }
                frames.push_back(std::move(frame));
                scope.step();
            }
            if (!found)
                throw CommandError("unrealSendPlume: every frame is empty");
            const Look look = lookOf(n);
            const glm::vec3 albedo = look.smokeColor * (1.0f - look.absorption);
            const json shading = {{"densityScale", look.smokeDensity},
                                  {"scatterColor", rgb(albedo)},
                                  {"absorptionColor", rgb(glm::vec3(1.0f) - albedo)},
                                  {"anisotropy", look.anisotropy},
                                  {"fireIntensity", look.fireIntensity * kFireRadiance},
                                  {"fireTemperature", look.fireTemperature},
                                  {"fireTint", rgb(look.fireTint)}};
            if (box)
            {
                const std::filesystem::path file = dir / (n.name() + ".box");
                const BoxAtlas b = writeBoxAtlas(frames, world, look, int(a.get<int64_t>("resolution", 64)), file);
                scope.step(double(frames.size()));
                json params = shading;
                params.update({{"file", paths::toUtf8(file)},
                               {"name", n.name()},
                               {"label", n.path()},
                               {"folder", a.get<std::string>("folder", "/Game/Lila/Plume")},
                               {"frames", b.frames},
                               {"frameRate", fps()},
                               {"startFrame", start},
                               {"dims", {b.dims.x, b.dims.y, b.dims.z}},
                               {"columns", b.columns},
                               {"peakDensity", b.peakDensity},
                               {"corner", ueVec(b.corner)},
                               {"axes", json::array({ueVec(b.axes[0]), ueVec(b.axes[1]), ueVec(b.axes[2])})}});
                return send("unrealSendPlume", "plumeBox", params, files.size() + frames.size());
            }
            for (size_t i = 0; i < frames.size(); ++i)
            {
                progress::checkCancel();
                std::shared_ptr<const Frame> frame = frames[i];
                if (frame->voxels() == 0)
                {
                    // An empty frame has no lattice of its own; Unreal wants every frame on the same one.
                    auto blank = std::make_shared<Frame>(*frame);
                    blank->indexToDomain = lattice;
                    frame = blank;
                }
                const std::filesystem::path file = framePath(paths::toUtf8(dir / (n.name() + ".####.vdb")), int64_t(i));
                writeVdb(file, *frame, world, {});
                files.push_back(paths::toUtf8(file));
                scope.step();
            }
            // The receiver places voxel (0, 0, 0)'s corner from these and takes each file's own offset from there.
            const glm::dmat4 toWorld = world * lattice;
            json params = shading;
            params.update({{"files", files},
                           {"grids", {{"density", "density"}, {"temperature", "temperature"}, {"flame", "flames"}, {"velocity", "vel"}}},
                           {"startFrame", start},
                           {"frameRate", fps()},
                           {"folder", a.get<std::string>("folder", "/Game/Lila/Plume")},
                           {"name", n.name()},
                           {"label", n.path()},
                           {"centre", ueVec(glm::dvec3(toWorld * glm::dvec4(glm::dvec3(hi - 1) * 0.5, 1.0)))},
                           {"axes", json::array({ueVec(glm::dvec3(toWorld[0])), ueVec(glm::dvec3(toWorld[1])), ueVec(glm::dvec3(toWorld[2]))})},
                           {"resolution", {hi.x, hi.y, hi.z}},
                           {"fireGrid", look.fireSource == FireSource::Flame ? "flames" : "temperature"},
                           {"temperatureRange", look.temperatureRange}});
            return send("unrealSendPlume", "placePlume", params, files.size());
        },
    });
    ctx.registerCommand({
        .name = "unrealSendPlumeFlipbook",
        .doc = "Render a Plume domain's flipbook and send it to Unreal: the sheets, MF_LilaFlipbookMotion for your own materials, and an "
               "instance of M_LilaPlumeFlipbook, lit by the scene's sun and sky through its six-way sheets, for a Niagara system of "
               "stacked sprites.",
        .positionalDoc = "domain (default the selection)",
        .flags = {{"start", "s", T::Int, nullptr, "First frame. Default is the domain's start frame."},
                  {"end", "e", T::Int, nullptr, "Last frame. Default start + 31."},
                  {"cellSize", "cs", T::Int, 256, "Pixels per frame.", {}, {}, 16.0, 2048.0},
                  {"loop", "l", T::Int, 0, "Frames at the end crossfaded into the start, so it loops.", {}, {}, 0.0},
                  {"layers", "ly", T::Int, 3, "Sprites stacked in a new Niagara system, each turned a little, so it reads less flat.", {}, {}, 1.0, 8.0},
                  {"folder", "f", T::String, "/Game/Lila/Plume", "Content folder."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            const NodeId id = domainNamed(g, a, "unrealSendPlumeFlipbook");
            connectedClient("unrealSendPlumeFlipbook");
            const std::string name = g.node(id)->name() + "_Flipbook";
            json call = {{"args", {g.path(id)}}, {"path", paths::toUtf8(link::cacheDir() / "plume" / name)}};
            for (const char* f : {"start", "end", "cellSize", "loop"})
                if (a.has(f))
                    call[f] = a.flags.at(f);
            json params = ops::execute("plumeExportFlipbook", call);
            params["name"] = name;
            params["folder"] = a.get<std::string>("folder", "/Game/Lila/Plume");
            params["layers"] = a.get<int64_t>("layers", 3);
            return send("unrealSendPlumeFlipbook", "plumeFlipbook", params, 4);
        },
    });
}
} // namespace plume
