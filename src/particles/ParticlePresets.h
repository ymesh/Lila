#pragma once

#include "core/Export.h"

#include "gn/Group.h"
#include "scene/Plug.h"

#include <nlohmann/json.hpp>

#include <optional>

#include <string>
#include <vector>

namespace lila::scene
{
class Graph;
}

/** Ready-made particle simulations: each a Simulation zone of particle nodes that works as soon as it is applied. */
namespace lila::particles
{
struct Preset
{
    std::string id, label, doc;
};

LILA_SCENE_API std::vector<Preset> presets();

/**
 * Builds the preset's group and applies it to the emitter mesh (a new one when emitter is empty). collider, when given, is
 * what presets that collide hit instead of the emitter. Throws CommandError.
 */
LILA_SCENE_API nlohmann::json createPreset(const std::string& id, const std::string& emitter, const std::string& collider);

/** A mesh's particle simulation: the last geometry nodes modifier on it whose group emits particles. */
struct LILA_SCENE_API Simulation
{
    scene::NodeId mesh = scene::kNoNode, modifier = scene::kNoNode;
    std::string group;
    gn::Group graph;

    /** The first node of a type, or null. */
    const gn::GNode* first(std::string_view type) const;
    /** A node input's value as set, or the input's default. Null when the node or input is missing. */
    nlohmann::json value(std::string_view type, std::string_view input) const;
};

/** For a mesh, or one of its modifiers. */
LILA_SCENE_API std::optional<Simulation> findSimulation(scene::Graph& g, scene::NodeId node);

void registerPresetCommands();
} // namespace lila::particles
