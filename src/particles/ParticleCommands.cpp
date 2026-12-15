#include "particles/ParticleCache.h"
#include "particles/ParticleExport.h"
#include "particles/ParticlePresets.h"

#include "core/Paths.h"
#include "core/Profile.h"
#include "link/RpcClient.h"
#include "link/UnrealLink.h"
#include "ops/Command.h"
#include "scene/Anim.h"
#include "scene/Graph.h"

#include <cmath>

namespace lila::particles
{
using json = nlohmann::json;
using Arg = ArgType;

namespace
{
scene::NodeId meshArg(const Args& a, const char* cmd)
{
    std::vector<std::string> objs = a.objects();
    if (objs.empty())
        throw CommandError(std::string(cmd) + ": give the mesh running the particle simulation, or select it");
    scene::Node* n = scene::Graph::current().find(objs.front());
    if (!n)
        throw CommandError(std::string(cmd) + ": no node named " + objs.front());
    return n->id();
}

std::pair<int64_t, int64_t> rangeArg(const Args& a)
{
    const auto& pb = scene::anim::playback();
    return {a.get<int64_t>("start", int64_t(std::llround(scene::anim::frameOf(pb.minTime)))),
            a.get<int64_t>("end", int64_t(std::llround(scene::anim::frameOf(pb.maxTime))))};
}

json bakeJson(const TextureBake& b)
{
    return {{"position", paths::toUtf8(b.position)}, {"orient", paths::toUtf8(b.orient)}, {"color", paths::toUtf8(b.color)},
            {"layout", paths::toUtf8(b.layout)},     {"rows", b.rows},                     {"frames", b.frames},
            {"width", b.width},                      {"height", b.height}};
}

const std::vector<FlagDef>& rangeFlags()
{
    static const std::vector<FlagDef> f = {{"start", "", Arg::Int, nullptr, "First frame. Defaults to the playback range's."},
                                                {"end", "", Arg::Int, nullptr, "Last frame. Defaults to the playback range's."}};
    return f;
}
} // namespace

void registerParticleCommands()
{
    registerPresetCommands();
    std::vector<FlagDef> bakeFlags = rangeFlags();
    bakeFlags.push_back({"folder", "", Arg::String, "", "Folder for the textures and layout. Defaults to the Unreal link's cache folder."});
    bakeFlags.push_back({"name", "", Arg::String, "", "Base name of the files. Defaults to the mesh's."});
    bakeFlags.push_back({"unrealAxes", "", Arg::Bool, true, "Write positions and rotations in Unreal's axes (Z up)."});
    ops::registerCommand({
        .name = "particleBakeTextures",
        .doc = "Bake a particle simulation into cache textures: one row per particle, one column per frame, for playback in Unreal.\n\n"
               "Writes T_<name>_Pos, T_<name>_Rot and T_<name>_Col as float EXR, and <name>.particles.json with the counts, frame rate, "
               "bounds and each row's id and frames alive. Returns the files written.",
        .positionalDoc = "mesh",
        .flags = bakeFlags,
        .undoable = false,
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            scene::Graph& g = scene::Graph::current();
            const scene::NodeId mesh = meshArg(a, "particleBakeTextures");
            auto [start, end] = rangeArg(a);
            try
            {
                Frames frames = sampleFrames(g, mesh, start, end);
                const std::string name = a.get<std::string>("name").empty() ? frames.name : a.get<std::string>("name");
                const fs::path folder = a.get<std::string>("folder").empty() ? link::cacheDir() / "particles" / name : paths::fromUtf8(a.get<std::string>("folder"));
                return bakeJson(bakeTextures(frames, folder, name, a.get<bool>("unrealAxes")));
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError(std::string("particleBakeTextures: ") + e.what());
            }
        },
    });

    for (const bool alembic : {false, true})
    {
        std::vector<FlagDef> exportFlags = rangeFlags();
        exportFlags.push_back({"file", "f", Arg::String, nullptr, alembic ? "The .abc to write." : "The .usda to write."});
        if (!alembic)
            exportFlags.push_back({"instancer", "", Arg::Bool, false, "Write a PointInstancer of a unit sphere instead of Points."});
        const char* name = alembic ? "particleExportAlembic" : "particleExportUsd";
        ops::registerCommand({
            .name = name,
            .doc = alembic ? "Write a particle simulation to Alembic: an OPoints with positions, ids, velocities and widths per frame, "
                             "and Cd, Alpha, age and orient as arbitrary parameters. Returns the file."
                           : "Write a particle simulation to USD: a Points prim (or a PointInstancer) with points, ids, velocities, "
                             "widths and primvars per frame, in Lila's axes (Y up, cm). Returns the file.",
            .positionalDoc = "mesh",
            .flags = exportFlags,
            .undoable = false,
            .run = [alembic, name](const Args& a) -> json {
                LILA_ZONE();

                scene::Graph& g = scene::Graph::current();
                const scene::NodeId mesh = meshArg(a, name);
                if (!a.has("file"))
                    throw CommandError(std::string(name) + ": give file");
                const fs::path file = paths::fromUtf8(a.get<std::string>("file"));
                auto [start, end] = rangeArg(a);
                try
                {
                    Frames frames = sampleFrames(g, mesh, start, end);
                    if (alembic)
                        writeAlembic(frames, file);
                    else
                        writeUsd(frames, file, a.get<bool>("instancer"));
                }
                catch (const std::exception& e)
                {
                    throw CommandError(std::string(name) + ": " + e.what());
                }
                return paths::toUtf8(file);
            },
        });
    }

    std::vector<FlagDef> sendFlags = rangeFlags();
    sendFlags.push_back({"folder", "", Arg::String, "/Game/Lila/Particles", "Content folder for the assets."});
    sendFlags.push_back({"name", "", Arg::String, "", "Asset base name. Defaults to the mesh's."});
    sendFlags.push_back({"place", "", Arg::Bool, true, "Place the system in the level at the mesh's position."});
    ops::registerCommand({
        .name = "unrealSendParticles",
        .doc = "Send a particle simulation to Unreal as a baked Niagara system that plays it back in sync.\n\n"
               "Bakes the cache textures, then LilaLink imports them and makes MF_LilaParticleCache (if missing), a material on it, "
               "a card mesh with one camera-facing quad per particle and NS_<name>, whose user parameters Time, Play Rate and Loop "
               "drive it. Returns what Unreal made.",
        .positionalDoc = "mesh",
        .flags = sendFlags,
        .undoable = false,
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            scene::Graph& g = scene::Graph::current();
            const scene::NodeId mesh = meshArg(a, "unrealSendParticles");
            auto [start, end] = rangeArg(a);
            Frames frames;
            try
            {
                frames = sampleFrames(g, mesh, start, end);
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError(std::string("unrealSendParticles: ") + e.what());
            }
            const std::string name = a.get<std::string>("name").empty() ? frames.name : a.get<std::string>("name");
            TextureBake bake;
            try
            {
                bake = bakeTextures(frames, link::cacheDir() / "particles" / name, name, true);
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError(std::string("unrealSendParticles: ") + e.what());
            }
            try
            {
                link::Link::get().ensureConnected();
            }
            catch (const std::runtime_error& e)
            {
                throw CommandError(std::string("not connected to Unreal: ") + e.what());
            }
            std::shared_ptr<link::RpcClient> client = link::Link::get().client();
            if (!client)
                throw CommandError("not connected to Unreal");
            const json features = link::Link::get().status().value("features", json::array());
            if (std::ranges::find(features, json("particleCache")) == features.end())
                throw CommandError("unrealSendParticles: the LilaLink plugin predates particle caches. Update it with File > Install LilaLink in Project...");
            json params = bakeJson(bake);
            params["folder"] = a.get<std::string>("folder");
            params["name"] = name;
            params["place"] = a.get<bool>("place");
            const glm::dvec3 origin(frames.world[3]);
            params["origin"] = {origin.x, origin.y, origin.z};
            link::RpcResult r = client->call("importParticleCache", params, 600000);
            if (!r.ok)
                throw CommandError("unrealSendParticles: " + r.error);
            json out = bakeJson(bake);
            out["unreal"] = r.result;
            return out;
        },
    });
}
} // namespace lila::particles
