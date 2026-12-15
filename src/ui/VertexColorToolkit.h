#pragma once

#include "core/Export.h"
#include "scene/Node.h"
#include "vcolor/Paint.h"

#include <QWidget>

#include <string>
#include <vector>

class QComboBox;
class QLabel;
class QTimer;
class QToolButton;
class QAction;
class QDoubleSpinBox;

namespace lila::ui
{
namespace controls
{
class Segmented;
class LevelsEditor;
class CurveEditor;
} // namespace controls

/** Dock object name for the Vertex Color Toolkit. */
inline constexpr const char* kVertexColorToolkitDock = "vertexColorToolkit";

/**
 * The Vertex Color Toolkit: the selected mesh's color sets, how the viewport shows them, painting, fills and adjustments,
 * the bakes into channels and the last operation's live settings. Brush settings stay in the paint tool's own panel.
 */
class LILA_UI_API VertexColorToolkit : public QWidget
{
    Q_OBJECT

public:
    explicit VertexColorToolkit(QWidget* parent = nullptr);
    ~VertexColorToolkit() override;

    /** Shows `settings` (the paint tool's brush settings) in the Brush section until it is destroyed. */
    void hostPaintSettings(QWidget* settings);
    /** Opens Levels and Curves on the selected meshes' current color sets, previewing live until Apply or Cancel. */
    void openAdjust();

protected:
    void showEvent(QShowEvent* e) override;

private:
    QToolButton* row(const std::string& id, const QString& label, QWidget* parent);
    std::string meshName() const;
    void setOp(const std::string& op);
    void refreshState();

    /** One mesh's colors as they were when Levels and Curves opened, and the corners it changes. */
    struct AdjustTarget
    {
        scene::NodeId mesh = scene::kNoNode;
        std::string name;
        std::string set;
        std::vector<glm::vec4> original;
        std::vector<geo::Index> corners;
    };
    QWidget* buildAdjust(QWidget* parent);
    bool snapshotAdjust();
    void restoreAdjust();
    void previewAdjust();
    void showAdjustChannel();
    void syncAdjustFields();
    void closeAdjust(bool apply);

    QLabel* mInfo = nullptr;
    QComboBox* mSets = nullptr;
    QToolButton* mSetMenu = nullptr;
    QAction* mHalf = nullptr;
    controls::Segmented* mView = nullptr;
    controls::Segmented* mChannel = nullptr;
    QWidget* mPaintSection = nullptr;
    QWidget* mPaintHost = nullptr;
    QWidget* mAdjustSection = nullptr;
    QLabel* mAdjustInfo = nullptr;
    controls::Segmented* mAdjustChannel = nullptr;
    controls::LevelsEditor* mLevels = nullptr;
    controls::CurveEditor* mCurve = nullptr;
    QDoubleSpinBox* mLevelFields[5]{};
    vcolor::Grade mGrade;
    std::vector<AdjustTarget> mAdjustTargets;
    /** The selected meshes when Levels and Curves opened, sets or not. */
    std::vector<scene::NodeId> mAdjustSelection;
    bool mAdjusting = false;
    QTimer* mRefresh = nullptr;
    std::vector<QToolButton*> mButtons;
    int mGraphListener = 0;
    int mPrefListener = 0;
};

/**
 * Shows the Vertex Color Toolkit and puts `settings` in its Brush section, which hides again when settings is destroyed.
 * False when the toolkit's dock doesn't exist.
 */
LILA_UI_API bool hostVertexPaintSettings(QWidget* settings);

/** Shows the Vertex Color Toolkit with Levels and Curves open on the selection. */
LILA_UI_API void openVertexColorAdjust();

/** Registers "window.vertexColorToolkit", which shows or hides the dock named kVertexColorToolkitDock. */
LILA_UI_API void registerVertexColorToolkitActions();
} // namespace lila::ui
