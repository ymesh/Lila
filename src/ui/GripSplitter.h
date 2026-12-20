#pragma once

#include "ui/Theme.h"

#include <QPainter>
#include <QSplitter>
#include <QSplitterHandle>

#include <algorithm>

namespace lila::ui
{
/** A splitter handle with a short grip line. */
class GripHandle : public QSplitterHandle
{
public:
    using QSplitterHandle::QSplitterHandle;

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.fillRect(rect(), themeShade(underMouse() ? 70 : 52));
        p.setPen(themeShade(120));
        int y = height() / 2, half = std::min(14, width() / 4);
        p.drawLine(width() / 2 - half, y, width() / 2 + half, y);
    }
    void enterEvent(QEnterEvent* e) override
    {
        QSplitterHandle::enterEvent(e);
        update();
    }
    void leaveEvent(QEvent* e) override
    {
        QSplitterHandle::leaveEvent(e);
        update();
    }
};

/** Stacks panes over each other with a visible bar to drag between them. */
class GripSplitter : public QSplitter
{
public:
    explicit GripSplitter(QWidget* parent = nullptr) : QSplitter(Qt::Vertical, parent) { setHandleWidth(5); }

protected:
    QSplitterHandle* createHandle() override { return new GripHandle(orientation(), this); }
};
} // namespace lila::ui
