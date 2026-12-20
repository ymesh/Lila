#pragma once

#include "core/Export.h"

#include <string>

/**
 * Warnings for modifiers that skip non-manifold geometry (bevels, subdivision, decimate): when one gets non-manifold
 * edges or points in its input, its mesh gets a warning in the Outliner and the Validation panel that counts them and
 * selects them. The check runs after each change, and the warning goes once the input is manifold again.
 */
namespace lila::scene::manifoldInput
{
/** The issue source the warnings carry. */
inline constexpr const char* kSource = "nonManifoldInput";

/** Marks a modifier node type ("bevelModifier") as one that needs manifold input. Extensions call this for their own. */
LILA_SCENE_API void require(const std::string& modifierType);
LILA_SCENE_API bool needed(const std::string& modifierType);

/** Marks the built-in types and starts watching the graph. */
LILA_SCENE_API void registerCommands();
} // namespace lila::scene::manifoldInput
