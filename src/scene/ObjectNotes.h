#pragma once

#include "core/Export.h"

#include <string>

namespace lila::scene
{
class Node;

namespace objectNotes
{
/** The added string attr holding an object's note, named as Maya names its own. */
inline constexpr const char* kAttr = "notes";

/** The object's note, empty when it has none. */
LILA_SCENE_API std::string of(const Node& n);
} // namespace objectNotes
} // namespace lila::scene
