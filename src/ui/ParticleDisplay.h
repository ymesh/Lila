#pragma once

#include "core/Export.h"
#include "render/FrameState.h"
#include "scene/Plug.h"

#include <functional>

namespace lila::scene
{
class Graph;
}

/**
 * Point clouds that geometry nodes modifiers end in (particles, scattered points) drawn in the viewport. Each cloud is
 * packed for the GPU once per evaluated result and drawn from there, so a scrubbed or playing simulation costs no
 * per-particle work on draw frames that don't change it.
 */
namespace lila::ui::particleDisplay
{
LILA_UI_API void draw(render::FrameState& s, scene::Graph& g, const std::function<bool(scene::NodeId)>& shown,
                      const std::function<glm::vec3(scene::NodeId)>& tint);

/** Points drawn in the last frame and packs made since start, for tests and perf checks. */
LILA_UI_API std::pair<size_t, size_t> stats();
} // namespace lila::ui::particleDisplay
