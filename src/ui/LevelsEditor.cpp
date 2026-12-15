#include "ui/LevelsEditor.h"

#include "ui/Theme.h"

#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>

namespace lila::ui::controls
{
namespace
{
constexpr double kRampHeight = 10.0;
constexpr double kHandle = 6.0;
constexpr float kMinSpan = 0.01f;
} // namespace

LevelsEditor::LevelsEditor(QWidget* parent) : QWidget(parent)
{
    setMouseTracking(true);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
}

void LevelsEditor::setLevels(const LevelValues& l)
{
    mLevels = l;
    update();
}

void LevelsEditor::setHistogram(std::vector<float> bins, const QColor& color)
{
    mBins = std::move(bins);
    mBinColor = color;
    update();
}

QRectF LevelsEditor::plot() const
{
    // Histogram, input handles, a gap, the output ramp and its handles.
    return QRectF(kHandle + 2, 4, width() - 2 * (kHandle + 2), height() - 4 - kHandle * 2 - 8 - kRampHeight - kHandle * 2);
}

QRectF LevelsEditor::outputRamp() const
{
    const QRectF r = plot();
    return QRectF(r.left(), r.bottom() + kHandle * 2 + 8, r.width(), kRampHeight);
}

double LevelsEditor::midPosition() const
{
    // Where the input maps to the middle of the output: t^(1/gamma) = 0.5.
    return mLevels.inBlack + (mLevels.inWhite - mLevels.inBlack) * std::pow(0.5, double(std::max(mLevels.gamma, 1e-3f)));
}

QPointF LevelsEditor::handlePoint(int h) const
{
    const QRectF r = plot(), o = outputRamp();
    auto x = [&](double v) { return r.left() + r.width() * std::clamp(v, 0.0, 1.0); };
    switch (h)
    {
    case InBlack: return {x(mLevels.inBlack), r.bottom()};
    case Mid: return {x(midPosition()), r.bottom()};
    case InWhite: return {x(mLevels.inWhite), r.bottom()};
    case OutBlack: return {x(mLevels.outBlack), o.bottom()};
    case OutWhite: return {x(mLevels.outWhite), o.bottom()};
    default: return {};
    }
}

int LevelsEditor::handleAt(QPointF p) const
{
    int best = None;
    double bestDist = 12.0;
    // The midtone first, so it wins where it sits on top of an end handle.
    for (int h : {Mid, InBlack, InWhite, OutBlack, OutWhite})
    {
        const QPointF c = handlePoint(h) + QPointF(0, kHandle);
        const double d = std::hypot(p.x() - c.x(), p.y() - c.y());
        if (d < bestDist)
        {
            best = h;
            bestDist = d;
        }
    }
    return best;
}

void LevelsEditor::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF r = plot();
    p.fillRect(r, themeColor("base"));

    if (!mBins.empty())
    {
        const float peak = std::max(1.0f, *std::max_element(mBins.begin(), mBins.end()));
        QPainterPath hist;
        hist.moveTo(r.bottomLeft());
        const size_t n = mBins.size();
        for (size_t i = 0; i < n; ++i)
        {
            // Square root keeps sparse bins visible beside a dominant one.
            const double h = std::sqrt(double(mBins[i]) / peak) * r.height();
            hist.lineTo(r.left() + r.width() * double(i) / double(n), r.bottom() - h);
            hist.lineTo(r.left() + r.width() * double(i + 1) / double(n), r.bottom() - h);
        }
        hist.lineTo(r.bottomRight());
        hist.closeSubpath();
        QColor fill = mBinColor.isValid() ? mBinColor : themeColor("dimText");
        fill.setAlphaF(0.55f);
        p.fillPath(hist, fill);
    }
    // Shade what the input range clips.
    QColor clip = themeColor("darkest");
    clip.setAlphaF(0.45f);
    p.fillRect(QRectF(r.left(), r.top(), r.width() * mLevels.inBlack, r.height()), clip);
    p.fillRect(QRectF(r.left() + r.width() * mLevels.inWhite, r.top(), r.width() * (1.0 - mLevels.inWhite), r.height()), clip);
    p.setPen(QPen(themeColor("border"), 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawRect(r);

    const QRectF o = outputRamp();
    QLinearGradient ramp(o.topLeft(), o.topRight());
    ramp.setColorAt(0.0, Qt::black);
    ramp.setColorAt(1.0, Qt::white);
    p.fillRect(o, ramp);
    p.drawRect(o);

    auto triangle = [&](int h, const QColor& fillColor) {
        const QPointF c = handlePoint(h);
        QPolygonF tri;
        tri << c << QPointF(c.x() - kHandle, c.y() + kHandle * 1.6) << QPointF(c.x() + kHandle, c.y() + kHandle * 1.6);
        p.setPen(QPen(h == mDrag ? themeColor("highlight") : themeColor("border"), 1.2));
        p.setBrush(fillColor);
        p.drawPolygon(tri);
    };
    triangle(InBlack, Qt::black);
    triangle(InWhite, Qt::white);
    triangle(Mid, QColor(128, 128, 128));
    triangle(OutBlack, Qt::black);
    triangle(OutWhite, Qt::white);
}

void LevelsEditor::dragTo(int h, double x)
{
    const QRectF r = plot();
    float v = float(std::clamp((x - r.left()) / std::max(r.width(), 1.0), 0.0, 1.0));
    LevelValues& l = mLevels;
    switch (h)
    {
    case InBlack: l.inBlack = std::min(v, l.inWhite - kMinSpan); break;
    case InWhite: l.inWhite = std::max(v, l.inBlack + kMinSpan); break;
    case Mid:
    {
        const float span = std::max(l.inWhite - l.inBlack, kMinSpan);
        const float t = std::clamp((v - l.inBlack) / span, 0.01f, 0.99f);
        l.gamma = std::clamp(float(std::log(double(t)) / std::log(0.5)), 0.01f, 9.99f);
        break;
    }
    case OutBlack: l.outBlack = v; break;
    case OutWhite: l.outWhite = v; break;
    default: return;
    }
    update();
}

void LevelsEditor::mousePressEvent(QMouseEvent* e)
{
    if (e->button() != Qt::LeftButton)
        return;
    mDrag = handleAt(e->position());
    update();
}

void LevelsEditor::mouseMoveEvent(QMouseEvent* e)
{
    if (mDrag == None)
    {
        setCursor(handleAt(e->position()) == None ? Qt::ArrowCursor : Qt::SizeHorCursor);
        return;
    }
    dragTo(mDrag, e->position().x());
    Q_EMIT levelsChanged(mLevels, false);
}

void LevelsEditor::mouseReleaseEvent(QMouseEvent*)
{
    if (mDrag == None)
        return;
    mDrag = None;
    update();
    Q_EMIT levelsChanged(mLevels, true);
}

void LevelsEditor::mouseDoubleClickEvent(QMouseEvent* e)
{
    const LevelValues reset;
    switch (handleAt(e->position()))
    {
    case InBlack: mLevels.inBlack = reset.inBlack; break;
    case Mid: mLevels.gamma = reset.gamma; break;
    case InWhite: mLevels.inWhite = reset.inWhite; break;
    case OutBlack: mLevels.outBlack = reset.outBlack; break;
    case OutWhite: mLevels.outWhite = reset.outWhite; break;
    default: return;
    }
    mDrag = None;
    update();
    Q_EMIT levelsChanged(mLevels, true);
}
} // namespace lila::ui::controls
