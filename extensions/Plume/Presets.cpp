// Starter setups: a domain's settings and the emitters and forces that make one effect.

#include "Plume.h"

#include <lila/Graph.h>
#include <lila/Node.h>
#include <lila/Plug.h>

#include <stdexcept>

using namespace lila;
using namespace lila::scene;

namespace plume
{
namespace
{
std::vector<Preset> makePresets()
{
    std::vector<Preset> out;
    out.push_back({"smoke", "Smoke", "A soft rising puff of smoke.",
                   {{"size", {160, 240, 160}}, {"buoyancy", 500.0}, {"cooling", 0.3}, {"turbulence", 120.0}, {"voxelSize", 4.0}},
                   {{{"name", "smokeEmitter"}, {"shape", 0}, {"radius", 15.0}, {"translate", {0, 15, 0}}, {"smoke", 1.0}, {"temperature", 1.0}}},
                   {}});
    out.push_back({"campfire", "Campfire", "Flickering flames over a fire pit, a thin smoke trail above.",
                   {{"size", {100, 160, 100}},
                    {"voxelSize", 2.5},
                    {"buoyancy", 420.0},
                    {"burnSmoke", 0.25},
                    {"flameDecay", 5.0},
                    {"turbulence", 140.0},
                    {"turbulenceScale", 12.0},
                    {"vorticity", 0.35},
                    {"cooling", 0.8},
                    {"fireTemperature", 2500.0},
                    {"smokeDensity", 6.0},
                    {"smokeColor", {0.3, 0.3, 0.3}}},
                   {{{"name", "fireEmitter"},
                     {"shape", 2},
                     {"radius", 20.0},
                     {"height", 8.0},
                     {"translate", {0, 4, 0}},
                     {"smoke", 0.0},
                     {"fuel", 1.5},
                     {"temperature", 1.2},
                     {"noise", 0.6},
                     {"noiseScale", 8.0},
                     {"noiseSpeed", 2.0}}},
                   {}});
    out.push_back({"torch", "Torch", "A tall licking flame on a torch head.",
                   {{"size", {50, 90, 50}}, {"fireIntensity", 3.0}, {"buoyancy", 300.0}, {"voxelSize", 1.5}, {"flameDecay", 7.0}, {"turbulence", 80.0}, {"turbulenceScale", 6.0},
                    {"burnSmoke", 0.3}, {"fireTemperature", 2700.0}, {"smokeDensity", 5.0}},
                   {{{"name", "torchEmitter"},
                     {"shape", 0},
                     {"radius", 6.0},
                     {"translate", {0, 6, 0}},
                     {"smoke", 0.0},
                     {"fuel", 2.0},
                     {"temperature", 1.5},
                     {"noise", 0.5},
                     {"noiseScale", 4.0},
                     {"noiseSpeed", 2.5}}},
                   {}});
    out.push_back({"candle", "Candle", "A small steady candle flame.",
                   {{"size", {16, 28, 16}}, {"fireIntensity", 20.0}, {"voxelSize", 0.5}, {"turbulence", 0.0}, {"vorticity", 0.1}, {"flameDecay", 10.0}, {"burnSmoke", 0.05},
                    {"smokeDissipation", 1.0}, {"fireTemperature", 2400.0}},
                   {{{"name", "wickEmitter"}, {"shape", 0}, {"radius", 1.2}, {"translate", {0, 2, 0}}, {"smoke", 0.0}, {"fuel", 3.0}, {"temperature", 1.5}, {"noise", 0.0}}},
                   {}});
    out.push_back({"explosion", "Explosion", "A fireball that blasts out, rolls upward and leaves a dark smoke cloud.",
                   {{"size", {500, 400, 500}},
                    {"burnHeat", 1.2}, {"fireIntensity", 1.5}, {"voxelSize", 6.0},
                    {"substeps", 3},
                    {"expansion", 3.0},
                    {"burnRate", 5.0},
                    {"burnSmoke", 2.5},
                    {"flameDecay", 2.0},
                    {"cooling", 1.0},
                    {"buoyancy", 260.0},
                    {"vorticity", 0.6},
                    {"turbulence", 300.0},
                    {"turbulenceScale", 40.0},
                    {"smokeDissipation", 0.1},
                    {"smokeColor", {0.25, 0.25, 0.25}},
                    {"smokeDensity", 8.0},
                    {"fireTemperature", 3100.0}},
                   {{{"name", "blastEmitter"},
                     {"shape", 0},
                     {"radius", 55.0},
                     {"translate", {0, 60, 0}},
                     {"mode", 1},
                     {"fuel", 110.0},
                     {"temperature", 60.0},
                     {"smoke", 80.0},
                     {"normalSpeed", 1600.0},
                     {"noise", 0.5},
                     {"noiseScale", 25.0},
                     {"useFrameRange", true},
                     {"emitStart", 1},
                     {"emitEnd", 3}}},
                   {}});
    out.push_back({"smokeColumn", "Smoke Column", "A thick dark column drifting in the wind, like a distant fire.",
                   {{"size", {300, 600, 300}},
                    {"buoyancy", 600.0}, {"cooling", 0.15}, {"voxelSize", 6.0},
                    {"wind", {90, 0, 0}},
                    {"windInfluence", 0.12},
                    {"turbulence", 150.0},
                    {"turbulenceScale", 60.0},
                    {"smokeColor", {0.2, 0.2, 0.2}},
                    {"smokeAbsorption", 0.6},
                    {"smokeDensity", 12.0}},
                   {{{"name", "columnEmitter"},
                     {"velocity", {0, 260, 0}}, {"shape", 2},
                     {"radius", 40.0},
                     {"height", 10.0},
                     {"translate", {0, 5, 0}},
                     {"smoke", 2.0},
                     {"temperature", 2.5},
                     {"noise", 0.5},
                     {"noiseScale", 30.0}}},
                   {}});
    out.push_back({"muzzleFlash", "Muzzle Flash", "A one-frame burst of flame and smoke out of a barrel, along +X.",
                   {{"size", {110, 40, 40}},
                    {"fireIntensity", 5.0}, {"velocityDamping", 0.5}, {"voxelSize", 1.25},
                    {"substeps", 4},
                    {"closedFloor", false},
                    {"expansion", 0.15},
                    {"burnRate", 15.0},
                    {"flameDecay", 12.0},
                    {"smokeDissipation", 0.8},
                    {"buoyancy", 60.0},
                    {"fireTemperature", 2900.0}},
                   {{{"name", "muzzleEmitter"},
                     {"rotate", {0, 0, 90}}, {"height", 8.0}, {"shape", 2},
                     {"radius", 2.5},
                     {"translate", {-48, 20, 0}},
                     {"mode", 1},
                     {"fuel", 520.0},
                     {"temperature", 40.0},
                     {"smoke", 30.0},
                     {"velocity", {5200, 0, 0}},
                     {"noise", 0.1},
                     {"noiseScale", 3.0},
                     {"useFrameRange", true},
                     {"emitStart", 1},
                     {"emitEnd", 3}}},
                   {}});
    out.push_back({"groundFog", "Ground Fog", "Low fog creeping along the floor.",
                   {{"size", {600, 80, 600}},
                    {"voxelSize", 6.0},
                    {"buoyancy", 0.0},
                    {"smokeWeight", 2.0},
                    {"wind", {30, 0, 0}},
                    {"windInfluence", 0.2},
                    {"turbulence", 30.0},
                    {"turbulenceScale", 100.0},
                    {"smokeDissipation", 0.02},
                    {"smokeColor", {0.85, 0.85, 0.85}},
                    {"smokeAbsorption", 0.05},
                    {"smokeDensity", 3.0}},
                   {{{"name", "fogEmitter"},
                     {"shape", 1},
                     {"size", {500, 10, 500}},
                     {"translate", {0, 5, 0}},
                     {"smoke", 0.5},
                     {"temperature", 0.0},
                     {"noise", 0.7},
                     {"noiseScale", 80.0},
                     {"noiseSpeed", 0.2}}},
                   {}});
    out.push_back({"steam", "Steam", "White steam rising from a vent and fading out.",
                   {{"size", {80, 160, 80}},
                    {"buoyancy", 300.0}, {"cooling", 0.4}, {"voxelSize", 2.0},
                    {"smokeColor", {0.9, 0.9, 0.9}},
                    {"smokeAbsorption", 0.02},
                    {"smokeDensity", 5.0},
                    {"smokeDissipation", 0.5},
                    {"turbulence", 60.0},
                    {"turbulenceScale", 15.0}},
                   {{{"name", "steamEmitter"},
                     {"shape", 2},
                     {"radius", 10.0},
                     {"height", 4.0},
                     {"translate", {0, 2, 0}},
                     {"smoke", 1.2},
                     {"temperature", 2.0},
                     {"velocity", {0, 150, 0}},
                     {"noise", 0.5}}},
                   {}});
    return out;
}
} // namespace

const std::vector<Preset>& presets()
{
    static const std::vector<Preset> all = makePresets();
    return all;
}

const Preset* findPreset(const std::string& id)
{
    for (const Preset& p : presets())
        if (p.id == id)
            return &p;
    return nullptr;
}

void applyAttrs(Graph& g, NodeId node, const json& attrs)
{
    for (auto it = attrs.begin(); it != attrs.end(); ++it)
    {
        if (it.key() == "name")
            continue;
        const Node* n = g.node(node);
        const int idx = n->type().attrIndex(it.key());
        if (idx < 0)
            throw std::invalid_argument("plume: " + n->name() + " has no attribute " + it.key());
        const AttrDef& def = n->type().attrs[size_t(idx)];
        const json& v = it.value();
        PlugValue value;
        switch (def.type)
        {
        case PlugType::Bool: value = v.is_boolean() ? v.get<bool>() : v.get<double>() != 0.0; break;
        case PlugType::Int:
        case PlugType::Enum: value = v.is_boolean() ? int64_t(v.get<bool>()) : int64_t(v.get<double>()); break;
        case PlugType::Float: value = v.get<double>(); break;
        case PlugType::Vec3: value = glm::dvec3(v.at(0).get<double>(), v.at(1).get<double>(), v.at(2).get<double>()); break;
        case PlugType::String: value = v.get<std::string>(); break;
        default: throw std::invalid_argument("plume: can't set " + it.key() + " from a preset");
        }
        g.setValue({node, idx}, value);
    }
}
} // namespace plume
