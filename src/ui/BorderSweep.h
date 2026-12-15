#pragma once

#include "core/Export.h"

#include <QVariantAnimation>
#include <QWidget>

#include <functional>

class QTimer;

namespace lila::ui
{
/**
 * A light that runs round the target's rounded border to draw the eye to it. It sits over the target, takes no input and
 * follows its size. One-shot by default; with repeatMs it sweeps again after each pause until stop() or the target goes.
 */
class LILA_UI_API BorderSweep : public QWidget
{
public:
    struct Options
    {
        int delayMs = 0;
        int durationMs = 1100;
        qreal radius = 4;
        /** The pause between sweeps; 0 sweeps once and removes itself. */
        int repeatMs = 0;
        /** While it returns true a due sweep waits, then tries again a second later. */
        std::function<bool()> hold;
    };

    BorderSweep(QWidget* target, Options options);

    /** Ends the sweeping and removes the overlay. */
    void stop();

protected:
    void paintEvent(QPaintEvent* e) override;
    bool eventFilter(QObject* watched, QEvent* e) override;

private:
    void startWhenFree();

    Options mOptions;
    QVariantAnimation mAnim;
    QTimer* mNext;
    qreal mT = 0;
};
} // namespace lila::ui
