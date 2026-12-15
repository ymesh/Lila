#include "ui/NodeCanvas.h"
#include "ui/NodeEditor.h"

#include "core/Log.h"
#include "core/PrefStore.h"
#include "ui/Controls.h"
#include "ui/FileDialog.h"
#include "ui/Theme.h"

#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace lila::ui
{
namespace
{
constexpr double kImageMargin = 40.0;
/** The longest side an export may have: past it the scale is lowered, and the dialog says so. */
constexpr int kMaxImageSide = 16384;

const char* kAreaPref = "/nodeEditor/imageArea";
const char* kScalePref = "/nodeEditor/imageScale";
const char* kTransparentPref = "/nodeEditor/imageTransparent";

QSize imageSize(const QRectF& rect, double scale)
{
    return QSize(int(std::ceil(rect.width() * scale)), int(std::ceil(rect.height() * scale)));
}

/** The scale that fits `rect` under the size limit, no more than `want`. */
double fittedScale(const QRectF& rect, double want)
{
    const double side = std::max(rect.width(), rect.height());
    return side <= 0.0 ? want : std::min(want, std::floor(kMaxImageSide / side * 100.0) / 100.0);
}
} // namespace

QRectF NodeCanvas::imageRect(ImageArea area) const
{
    QRectF r;
    if (area == ImageArea::View)
        return mapToScene(viewport()->rect()).boundingRect();
    for (QGraphicsItem* item : mScene.items())
        if (item->isVisible() && !item->parentItem() && (area == ImageArea::Graph || item->isSelected()))
            r = r.isNull() ? item->sceneBoundingRect() : r.united(item->sceneBoundingRect());
    return r.isNull() ? QRectF() : r.adjusted(-kImageMargin, -kImageMargin, kImageMargin, kImageMargin);
}

QImage NodeCanvas::renderImage(const QRectF& rect, double scale, bool transparent)
{
    const QSize size = imageSize(rect, scale);
    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull())
        return image;
    image.fill(Qt::transparent);

    // The picture shows the graph, not what is picked in it. Signals stay quiet so the editor's selection is untouched.
    const QList<QGraphicsItem*> selected = mScene.selectedItems();
    {
        const QSignalBlocker block(&mScene);
        for (QGraphicsItem* item : selected)
            item->setSelected(false);
    }
    {
        QPainter p(&image);
        p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing | QPainter::SmoothPixmapTransform);
        p.scale(scale, scale);
        p.translate(-rect.topLeft());
        if (transparent)
            drawZones(&p);
        else
            drawBackground(&p, rect);
        p.resetTransform();
        mScene.render(&p, QRectF(QPointF(0, 0), QSizeF(size)), rect, Qt::IgnoreAspectRatio);
    }
    {
        const QSignalBlocker block(&mScene);
        for (QGraphicsItem* item : selected)
            item->setSelected(true);
    }
    return image;
}

void NodeEditor::exportImage()
{
    using Area = NodeCanvas::ImageArea;
    PrefStore& prefs = PrefStore::get();
    const bool hasSelection = !mCanvas->imageRect(Area::Selection).isEmpty();

    QDialog dlg(this);
    dlg.setWindowTitle("Export Graph Image");
    auto* form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight);

    auto* area = new controls::Segmented(&dlg);
    area->add("Whole Graph", {}, "Every node, frame and note", int(Area::Graph));
    QToolButton* selection = area->add("Selection", {}, "The selected nodes, frames and notes", int(Area::Selection));
    area->add("View", {}, "What the editor shows now", int(Area::View));
    selection->setEnabled(hasSelection);
    int areaPick = prefs.value<int>("general", kAreaPref, int(Area::Graph));
    if (areaPick == int(Area::Selection) && !hasSelection)
        areaPick = int(Area::Graph);
    area->setCurrent(areaPick);
    form->addRow("Area", area);

    auto* scale = new controls::Segmented(&dlg);
    for (int s : {1, 2, 3, 4})
        scale->add(QString("%1x").arg(s), {}, QString("%1 times the size at 100% zoom").arg(s), s);
    scale->setCurrent(std::clamp(prefs.value<int>("general", kScalePref, 2), 1, 4));
    form->addRow("Scale", scale);

    auto* background = new controls::Segmented(&dlg);
    background->add("Canvas", {}, "The editor's background and dot grid", 0);
    background->add("Transparent", {}, "No background, for laying the graph over other pictures", 1);
    background->setCurrent(prefs.value<bool>("general", kTransparentPref, false) ? 1 : 0);
    form->addRow("Background", background);

    auto* sizeLabel = new QLabel(&dlg);
    controls::setRole(sizeLabel, "dim");
    form->addRow("Size", sizeLabel);

    auto* copy = new QPushButton("Copy", &dlg);
    copy->setToolTip("Put the image on the clipboard, to paste in a post or document");
    auto* save = new QPushButton("Save...", &dlg);
    save->setDefault(true);
    auto* cancel = new QPushButton("Cancel", &dlg);
    auto* buttons = new QHBoxLayout;
    buttons->addStretch(1);
    buttons->addWidget(copy);
    buttons->addWidget(save);
    buttons->addWidget(cancel);

    auto* lay = new QVBoxLayout(&dlg);
    lay->addLayout(form);
    lay->addSpacing(8);
    lay->addLayout(buttons);

    auto pickedRect = [&] { return mCanvas->imageRect(Area(area->current())); };
    auto refresh = [&] {
        const QRectF r = pickedRect();
        const double want = scale->current();
        const double s = fittedScale(r, want);
        const QSize px = imageSize(r, s);
        QLocale loc;
        QString text = r.isEmpty() ? QString("Nothing to show") : QString("%1 x %2 px").arg(loc.toString(px.width()), loc.toString(px.height()));
        if (!r.isEmpty() && s < want)
            text += QString(", at %1x: the longest side is capped at %2 px").arg(s).arg(loc.toString(kMaxImageSide));
        sizeLabel->setText(text);
        copy->setEnabled(!r.isEmpty());
        save->setEnabled(!r.isEmpty());
    };
    connect(area, &controls::Segmented::picked, &dlg, refresh);
    connect(scale, &controls::Segmented::picked, &dlg, refresh);
    refresh();

    auto render = [&] {
        prefs.set("general", kAreaPref, area->current());
        prefs.set("general", kScalePref, scale->current());
        prefs.set("general", kTransparentPref, background->current() == 1);
        const QRectF r = pickedRect();
        return mCanvas->renderImage(r, fittedScale(r, scale->current()), background->current() == 1);
    };
    connect(copy, &QPushButton::clicked, &dlg, [&] {
        const QImage image = render();
        if (image.isNull())
            return showError("The graph image didn't fit in memory. Pick a smaller scale or area.");
        QApplication::clipboard()->setImage(image);
        log::info("copied a {} x {} graph image", image.width(), image.height());
        dlg.accept();
    });
    connect(save, &QPushButton::clicked, &dlg, [&] {
        const QString name = (mGroup.isEmpty() ? QString("graph") : mGroup) + ".png";
        const QString path = fileDialog::getSaveFileName(&dlg, "Export Graph Image", name, "PNG images (*.png)");
        if (path.isEmpty())
            return;
        const QImage image = render();
        if (image.isNull() || !image.save(path, "PNG"))
            return showError("Couldn't write " + path + ". Pick another folder, or a smaller scale or area.");
        log::info("saved graph image {} ({} x {})", path.toStdString(), image.width(), image.height());
        dlg.accept();
    });
    connect(cancel, &QPushButton::clicked, &dlg, &QDialog::reject);
    dlg.exec();
}
} // namespace lila::ui
