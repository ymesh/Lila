#pragma once

#include "core/Export.h"

#include "scene/Plug.h"
#include "ui/ViewInfo.h"

#include <QPointF>
#include <nlohmann/json.hpp>

#include <optional>
#include <vector>

namespace lila::scene
{
class Node;
}

namespace lila::ui::arrayHandles
{
/** The handles a selected array shows in the viewport; which ones depend on its mode. */
enum class Handle
{
    Spacing,  // linear step, or grid spacing along the first in-plane axis
    Count,    // linear count, or the grid count along the first in-plane axis
    SpacingB, // grid spacing along the second in-plane axis
    CountB,   // grid count along the second in-plane axis
    Angle,    // radial: the angle the copies span
    Step,     // radial: the first copy, dragged round to set the count
    Rise,     // radial: height of the last copy along the axis
};

/** Where a handle of the array sits on screen; nullopt when its mode does not show it. */
LILA_UI_API std::optional<QPointF> handlePos(const scene::Node& array, Handle h, const ViewInfo& view);

/**
 * The array call Edit > Array runs on the objects: every setting spelled out, sized from their bounds, so the adjust
 * popup shows real values for every mode.
 */
LILA_UI_API nlohmann::json makeCall(const std::vector<scene::NodeId>& objects);

/** The array handle provider and the Edit > Array and Bake Array actions. */
LILA_UI_API void registerArrayHandles();
} // namespace lila::ui::arrayHandles
