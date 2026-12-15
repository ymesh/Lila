#pragma once

#include "core/Export.h"

#include <QColor>
#include <QWidget>

#include <vector>

namespace lila::ui::controls
{
/** Input and output levels as an image editor shows them; gamma above 1 brightens the midtones. */
struct LevelValues
{
    float inBlack = 0.0f;
    float inWhite = 1.0f;
    float gamma = 1.0f;
    float outBlack = 0.0f;
    float outWhite = 1.0f;
};

/**
 * A levels control: a histogram with black, midtone and white handles under it, and an output ramp with black and white
 * handles. Dragging the midtone handle sets gamma; double-click any handle to put it back.
 */
class LILA_UI_API LevelsEditor : public QWidget
{
    Q_OBJECT

public:
    explicit LevelsEditor(QWidget* parent = nullptr);
    void setLevels(const LevelValues& l);
    const LevelValues& levels() const { return mLevels; }
    /** Bin counts over 0..1, drawn in `color`; empty hides the histogram. */
    void setHistogram(std::vector<float> bins, const QColor& color);
    QSize sizeHint() const override { return {240, 150}; }
    QSize minimumSizeHint() const override { return {160, 120}; }

Q_SIGNALS:
    /** final is false while dragging, true on release. */
    void levelsChanged(lila::ui::controls::LevelValues levels, bool final);

protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent* e) override;
    void mouseMoveEvent(QMouseEvent* e) override;
    void mouseReleaseEvent(QMouseEvent* e) override;
    void mouseDoubleClickEvent(QMouseEvent* e) override;

private:
    enum Handle
    {
        None = -1,
        InBlack,
        Mid,
        InWhite,
        OutBlack,
        OutWhite,
    };
    QRectF plot() const;
    QRectF outputRamp() const;
    double midPosition() const;
    QPointF handlePoint(int h) const;
    int handleAt(QPointF p) const;
    void dragTo(int h, double x);

    LevelValues mLevels;
    std::vector<float> mBins;
    QColor mBinColor;
    int mDrag = None;
};
} // namespace lila::ui::controls
