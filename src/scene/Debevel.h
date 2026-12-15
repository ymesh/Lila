#pragma once

#include "core/Export.h"

#include "geo/Debevel.h"
#include "scene/Modifiers.h"

#include <memory>
#include <vector>

namespace lila::scene
{
/**
 * Hand edits to a debevelModifier's strips, stored as face refs on the modifier's input mesh so they survive upstream
 * topology changes. The capacities say which mesh the ids belong to.
 */
struct LILA_SCENE_API DebevelOverrides final : Data
{
    std::vector<geo::FaceRef> add;
    std::vector<geo::FaceRef> remove;
    geo::Index points = 0;
    geo::Index edges = 0;
    geo::Index faces = 0;

    const char* kind() const override { return "debevelOverrides"; }
    json toJson() const override;
    static DataPtr fromJson(const json& j);
};

/** What a debevelModifier found on its last evaluation: face ids on its input mesh, edge ids on its output. */
struct DebevelState final : Data
{
    MeshPtr mesh;
    geo::DebevelResult result;
    int lost = 0; // overrides that matched no face

    const char* kind() const override { return "debevelState"; }
    json toJson() const override { return {{"kind", kind()}, {"strips", result.strips}, {"skipped", result.skipped}}; }
};

namespace debevel
{
LILA_SCENE_API bool isDebevel(const Node& n);
LILA_SCENE_API bool editing(const Node& modifier);
/** The modifier's last result, null before it evaluated. Evaluates the graph. */
LILA_SCENE_API std::shared_ptr<const DebevelState> state(Graph& g, NodeId modifier);

LILA_SCENE_API void registerTypes();
LILA_SCENE_API void registerCommands();
} // namespace debevel
} // namespace lila::scene
