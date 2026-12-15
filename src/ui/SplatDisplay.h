#pragma once

#include "core/Export.h"
#include "render/FrameState.h"
#include "scene/Plug.h"
#include "ui/ViewInfo.h"

#include <functional>

namespace lila::scene
{
class Graph;
}

/**
 * Gaussian splats in the viewport: each node's splats packed for the GPU once, and a back-to-front order per view sorted
 * on a worker as the camera moves. A live view draws the last order while the next sorts.
 */
namespace lila::ui::splatDisplay
{
/** Adds the frame's splat draws. complete reads and sorts what the view needs before returning, for renders and captures. */
LILA_UI_API void draw(render::FrameState& s, const ViewInfo& view, scene::Graph& g, const std::function<bool(scene::NodeId)>& shown,
                      const std::function<glm::vec3(scene::NodeId)>& tint, bool complete = false);

/** Picking, and the redraw when a capture finishes loading. */
LILA_UI_API void registerUi();
} // namespace lila::ui::splatDisplay
