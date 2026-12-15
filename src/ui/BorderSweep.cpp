#include "ui/BorderSweep.h"

#include "ui/Theme.h"

#include <QEvent>
#include <QPainter>
#include <QPainterPath>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace lila::ui
{
BorderSweep::BorderSweep(QWidget* target, Options options) : QWidget(target), mOptions(std::move(options)), mNext(new QTimer(this))
{
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setGeometry(target->rect());
    target->installEventFilter(this);
    mAnim.setStartValue(0.0);
    mAnim.setEndValue(1.0);
    mAnim.setDuration(mOptions.durationMs);
    mAnim.setEasingCurve(QEasingCurve::InOutSine);
    connect(&mAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) {
        mT = v.toReal();
        update();
    });
    connect(&mAnim, &QVariantAnimation::finished, this, [this] {
        mT = 0;
        update();
        if (mOptions.repeatMs <= 0)
            deleteLater();
        else
            mNext->start(mOptions.repeatMs);
    });
    mNext->setSingleShot(true);
    connect(mNext, &QTimer::timeout, this, [this] { startWhenFree(); });
    mNext->start(std::max(0, mOptions.delayMs));
    raise();
    show();
}

void BorderSweep::stop()
{
    mNext->stop();
    mAnim.stop();
    deleteLater();
}

void BorderSweep::startWhenFree()
{
    if (mOptions.hold && mOptions.hold())
    {
        mNext->start(1000);
        return;
    }
    raise();
    mAnim.start();
}

bool BorderSweep::eventFilter(QObject* watched, QEvent* e)
{
    if (watched == parent() && e->type() == QEvent::Resize)
        setGeometry(parentWidget()->rect());
    return QWidget::eventFilter(watched, e);
}

void BorderSweep::paintEvent(QPaintEvent*)
{
    if (mT <= 0)
        return;
    constexpr qreal kTail = 0.4;
    constexpr int kSteps = 48;
    QPainterPath path;
    path.addRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), mOptions.radius, mOptions.radius);
    // The head runs past the end so the tail follows it all the way round and out.
    const qreal head = mT * (1 + kTail);
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    QColor c = themeColor("brightText");
    for (int i = 0; i < kSteps; ++i)
    {
        const qreal a = std::min(head - kTail * i / kSteps, 1.0), b = std::max(head - kTail * (i + 1) / kSteps, 0.0);
        if (a <= b)
            continue;
        const qreal fall = std::pow(1.0 - qreal(i) / kSteps, 1.6);
        const QLineF seg(path.pointAtPercent(b), path.pointAtPercent(a));
        c.setAlphaF(float(0.25 * fall));
        p.setPen(QPen(c, 4, Qt::SolidLine, Qt::FlatCap));
        p.drawLine(seg);
        c.setAlphaF(float(0.9 * fall));
        p.setPen(QPen(c, 1.5, Qt::SolidLine, Qt::FlatCap));
        p.drawLine(seg);
    }
}
} // namespace lila::ui
