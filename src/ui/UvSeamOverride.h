#pragma once

#include <QFrame>

class QLabel;
class QToolButton;

namespace lila::ui
{
/**
 * The UV Toolkit's Seam View row: picks the seam view override (uvSeamViewOverride) that Auto UV, Auto Seams and Hose UVs
 * hide seams from instead of every seam view in the scene. While one is set the row turns into a warning plate naming it,
 * with a button that clears it. Their option boxes hold the same picker as a plain field, under a warning of their own.
 */
class SeamOverrideRow : public QFrame
{
public:
    /** field: just the picker, for a form that labels it itself. */
    explicit SeamOverrideRow(QWidget* parent = nullptr, bool field = false);
    ~SeamOverrideRow() override;

    /** Reads the override from the scene and redraws. */
    void refresh();

private:
    void fillMenu();
    void queueRefresh();

    QLabel* mLabel = nullptr;
    QToolButton* mPick = nullptr;
    QToolButton* mClear = nullptr;
    int mListener = -1;
    int mSettingsListener = -1;
    bool mField = false;
    bool mQueued = false;
};
} // namespace lila::ui
