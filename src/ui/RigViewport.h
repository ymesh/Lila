#pragma once

#include "core/Export.h"

#include <cstdint>
#include <unordered_map>

#include <glm/vec4.hpp>

namespace lila::ui
{
/**
 * Joint drawing and picking in every viewport, the joint tool, and the "rig.*" actions (joint tool, orient, mirror,
 * bind, paint weights, constraints). Call once after the built-in actions are registered.
 */
LILA_UI_API void registerRigViewport();

/** The joint a paint tool is painting, drawn in a faint tint of the selection colour; kNoNode (0) for none. */
LILA_UI_API void setPaintedJoint(uint64_t joint);
/** Joints drawn in their own colours for a moment (weight paint's inspect shows each joint's weight under the brush); empty for none. */
LILA_UI_API void setJointTints(std::unordered_map<uint64_t, glm::vec4> tints);

/** general prefs: the selected joint's colour (sRGB "#rrggbb"), and how sharply its ancestors step away from it (1 normal). */
inline constexpr const char* kJointSelectedColor = "/rig/jointSelectedColor";
inline constexpr const char* kJointDefaultSelectedColor = "#47ff85";
inline constexpr const char* kJointChainSeparation = "/rig/jointChainSeparation";
/** general pref: an ancestor's bones to children off the selected chain take the chain colour too. Off by default. */
inline constexpr const char* kJointChainBranches = "/rig/jointChainBranches";
} // namespace lila::ui
