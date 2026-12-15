#pragma once

#include "core/Export.h"

#include <QString>
#include <QWidget>

#include <string>

class QLabel;
class QListWidget;
class QToolButton;

namespace lila::ui::controls
{
class Segmented;
}

namespace lila::ui
{
inline constexpr const char* kUndoHistoryDock = "undoHistory";

/** A step's recorded label as users read it. */
LILA_UI_API QString undoStepLabel(const std::string& raw);

/**
 * Compact list of undo steps by their display labels: click a row to undo or redo to it. The footer filters selection
 * steps, holds the flush actions in its overflow menu and shows the history's size.
 */
class LILA_UI_API UndoHistoryPanel : public QWidget
{
public:
    explicit UndoHistoryPanel(QWidget* parent = nullptr);

protected:
    void showEvent(QShowEvent* e) override;

private:
    void scheduleRefresh();
    void refresh();

    QListWidget* mList = nullptr;
    controls::Segmented* mSteps = nullptr;
    QLabel* mFooter = nullptr;
    QToolButton* mRecord = nullptr;
    bool mPending = false;
};
} // namespace lila::ui
