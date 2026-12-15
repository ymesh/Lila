#pragma once

#include "core/Export.h"

#include <QString>

#include <string>

/** Apprentice's docks: the learner's step panel, the Learn hub and the lesson editor. */
namespace lila::ui::apprenticePanels
{
inline constexpr const char* kStepDock = "apprenticeStep";
inline constexpr const char* kHubDock = "apprenticeHub";
inline constexpr const char* kEditorDock = "apprenticeEditor";
inline constexpr const char* kRecordingDock = "apprenticeRecording";

void registerPanels();
/** Redraws the step panel from the running lesson. */
LILA_UI_API void refreshStep();
/** The step panel's Hint and Show Me, for the actions that reach them from a hotkey or search. */
LILA_UI_API void nextHint();
LILA_UI_API void showMe();
/** Reloads the lesson editor from the draft. */
LILA_UI_API void refreshEditor();

/** Step text as rich text: tokens as the learner's labels and key caps, **bold**, line breaks; any HTML escaped. */
LILA_UI_API QString richStepText(const std::string& text);
} // namespace lila::ui::apprenticePanels
