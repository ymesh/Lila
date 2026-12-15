#pragma once

#include "core/Export.h"

class QWidget;

namespace lila::ui::unrealSetup
{
/**
 * Install LilaLink in Project...: checks the project's engine for what building LilaLink needs, offers to install what is
 * missing, then builds LilaLink with the engine and puts it in the project.
 */
LILA_UI_API void installPlugin(QWidget* parent);

/** Install Build Tools...: installs the C++ tools a project's engine asks for, after showing what and asking. */
LILA_UI_API void installBuildTools(QWidget* parent);

/** Registers the actions. */
LILA_UI_API void registerActions(QWidget* window);
} // namespace lila::ui::unrealSetup
