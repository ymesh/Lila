#pragma once

#include <QString>

#include <string>
#include <utility>
#include <vector>

class QWidget;

/** The settings unrealSend reads from the unreal prefs (/send/...), edited before a first send or from the LilaLink menu. */
namespace lila::ui::unrealSendOptions
{
/** Collision values for /send/collision with their labels; "" leaves it to the import. */
std::vector<std::pair<QString, std::string>> collisionChoices();

/**
 * Opens the settings. With newObjects > 0 it asks before a send (Send and Cancel) and returns whether to go on; with 0
 * it only edits them. Accepting stores every field in the prefs.
 */
bool edit(QWidget* parent, int newObjects);
} // namespace lila::ui::unrealSendOptions
