#pragma once

#include "core/Export.h"

#include <string>

/** Particles in the Create and Effects menus: the presets, and sending or exporting a simulation. */
namespace lila::ui::particleUi
{
LILA_UI_API void registerUi();
/** The Tabler icon for a preset id. */
LILA_UI_API const char* presetIcon(const std::string& preset);
} // namespace lila::ui::particleUi
