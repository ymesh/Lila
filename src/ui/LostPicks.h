#pragma once

#include "core/Export.h"

#include "scene/Node.h"

#include <QString>

class QHBoxLayout;
class QLabel;
class QPushButton;

namespace lila::ui
{
/**
 * A modifier panel's status text with a Clear Lost button beside it, for picks its input mesh no longer has. The button
 * shows only while there are some.
 */
struct PickStatus
{
    QHBoxLayout* row = nullptr;
    QLabel* text = nullptr;
    QPushButton* clearLost = nullptr;

    void show(const QString& status, int lost, bool editing) const;
};
PickStatus pickStatus(scene::NodeId modifier);

/** The Extrude modifier's panel and the Clear Lost Picks action. */
LILA_UI_API void registerLostPicksUi();
} // namespace lila::ui
