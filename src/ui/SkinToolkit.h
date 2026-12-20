#pragma once

#include "core/Export.h"

#include <QWidget>

#include <string>
#include <vector>

class QComboBox;
class QLabel;
class QTimer;
class QToolButton;

namespace lila::ui
{
/** Dock object name for the Skin Toolkit. */
inline constexpr const char* kSkinToolkitDock = "skinToolkit";
/** The Skin Toolkit's docs pages, offered as a menu by its book buttons. */
inline constexpr const char* kSkinDocs = "weight-painting,skinning,rigging";

/**
 * The Skin Toolkit: skeleton building, binding, weight commands, automatic weights, the weight proxy and weight display,
 * with the selected mesh's skin summary. While Paint Weights is active its settings (influences, brush, layers) show here.
 */
class LILA_UI_API SkinToolkit : public QWidget
{
    Q_OBJECT

public:
    explicit SkinToolkit(QWidget* parent = nullptr);
    ~SkinToolkit() override;

    /** Shows `settings` (the weight paint tool's palette) in the Paint section until it is destroyed. */
    void hostPaintSettings(QWidget* settings);

protected:
    void showEvent(QShowEvent* e) override;

private:
    QToolButton* row(const std::string& id, const QString& label, QWidget* parent);
    void refreshState();
    void setMethod(int method);

    QLabel* mInfo = nullptr;
    QWidget* mMethodRow = nullptr;
    QComboBox* mMethod = nullptr;
    QWidget* mPaintSection = nullptr;
    QWidget* mPaintHost = nullptr;
    QTimer* mRefresh = nullptr;
    std::vector<QToolButton*> mButtons;
    int mGraphListener = 0;
    int mPrefListener = 0;
};

/**
 * Shows the Skin Toolkit and puts `settings` in its Paint section, which hides again when settings is destroyed. False
 * when the toolkit's dock doesn't exist.
 */
LILA_UI_API bool hostSkinPaintSettings(QWidget* settings);

/** Registers "window.skinToolkit", which shows or hides the dock named kSkinToolkitDock. */
LILA_UI_API void registerSkinToolkitActions();
} // namespace lila::ui
