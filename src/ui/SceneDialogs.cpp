#include "ui/SceneDialogs.h"

#include "core/CrashHandler.h"
#include "core/CrashReport.h"
#include "core/Events.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/PrefStore.h"
#include "core/Progress.h"
#include "core/Workspace.h"
#include "io/Examples.h"
#include "io/SceneFile.h"
#include "io/SceneHistory.h"
#include "learn/Library.h"
#include "learn/Progress.h"
#include "ui/Actions.h"
#include "ui/Apprentice.h"
#include "ui/BorderSweep.h"
#include "ui/SampleScenes.h"
#include "ui/SceneThumbs.h"
#include "ui/Telemetry.h"
#include "ui/AchievementRules.h"
#include "ui/Controls.h"
#include "ui/Credits.h"
#include "ui/CreditsDialog.h"
#include "ui/DocsUi.h"
#include "ui/FeatureStatus.h"
#include "ui/FileDialog.h"
#include "ui/Icons.h"
#include "ui/IssueReport.h"
#include "ui/ReleaseNotes.h"
#include "ui/Telemetry.h"
#include "ui/Theme.h"
#include "ui/WelcomeNews.h"
#include "vcs/SourceControl.h"

#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QUrl>
#include <QCheckBox>
#include <QDate>
#include <QDateTime>
#include <QFile>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QListWidget>
#include <QMainWindow>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QSvgRenderer>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

namespace lila::ui
{
namespace fs = std::filesystem;
namespace history = io::history;
using json = nlohmann::json;

namespace
{
constexpr int kPathRole = Qt::UserRole;
constexpr int kKindRole = Qt::UserRole + 1;
constexpr int kRevisionRole = Qt::UserRole + 2;
constexpr int kDescriptionRole = Qt::UserRole + 3;
constexpr int kSampleRole = Qt::UserRole + 5;
constexpr int kBadgeRole = Qt::UserRole + 6;
constexpr int kFolderRole = Qt::UserRole + 7;
constexpr int kFormatRole = Qt::UserRole + 8;
constexpr int kAgeRole = Qt::UserRole + 9;
constexpr int kThumbRole = Qt::UserRole + 10;
/** Every card on the welcome page: examples, samples and news. */
constexpr qreal kCardRadius = 8;

/** Lila's blue, from its icon: the welcome page's one hue, in every theme including Monotone. */
const QColor kBrand(0x20, 0x7e, 0xf4);

bool lightTheme()
{
    return themeColor("window").lightnessF() > 0.5;
}

/** The brand blue for text and marks, lightened on dark backgrounds so it reads. */
QColor brandInk()
{
    return lightTheme() ? kBrand : QColor(0x6c, 0xa8, 0xff);
}

/** The faint edge that catches the light on a card. */
QColor cardEdge()
{
    return lightTheme() ? QColor(0, 0, 0, 20) : QColor(255, 255, 255, 16);
}

/** How far a hovered card's image zooms in, and how long it takes. */
constexpr qreal kHoverZoom = 0.05;
constexpr int kHoverMs = 160;

/** pix cropped to fill size with rounded corners; a flat tile when pix is null. */
QPixmap roundedThumb(const QPixmap& pix, QSize size, qreal radius, qreal dpr)
{
    QPixmap out(size * dpr);
    out.setDevicePixelRatio(dpr);
    out.fill(Qt::transparent);
    QPainter p(&out);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    QPainterPath clip;
    clip.addRoundedRect(QRectF(0, 0, size.width(), size.height()), radius, radius);
    p.setClipPath(clip);
    const QRectF target(0, 0, size.width(), size.height());
    if (pix.isNull())
        p.fillRect(target, themeColor("altBase"));
    else
    {
        const qreal f = std::max(target.width() / pix.width(), target.height() / pix.height());
        const QSizeF crop(target.width() / f, target.height() / f);
        p.drawPixmap(target, pix, QRectF(QPointF((pix.width() - crop.width()) / 2, (pix.height() - crop.height()) / 2), crop));
    }
    return out;
}

/** pix filling target with rounded corners, zoomed in about its centre by zoom. */
void drawZoomed(QPainter& p, const QRectF& target, const QPixmap& pix, qreal radius, qreal zoom)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    QPainterPath clip;
    clip.addRoundedRect(target, radius, radius);
    p.setClipPath(clip);
    if (pix.isNull())
        p.fillRect(target, themeColor("altBase"));
    else
    {
        const qreal f = std::max(target.width() / pix.width(), target.height() / pix.height()) * zoom;
        const QSizeF crop(target.width() / f, target.height() / f);
        p.drawPixmap(target, pix, QRectF(QPointF((pix.width() - crop.width()) / 2, (pix.height() - crop.height()) / 2), crop));
    }
    p.restore();
}

/** A value that eases to 1 while a widget is hovered and back to 0 after, repainting another widget as it moves. */
class HoverEase : public QObject
{
public:
    HoverEase(QWidget* watched, QWidget* repaint) : QObject(watched), mRepaint(repaint)
    {
        watched->setAttribute(Qt::WA_Hover);
        watched->installEventFilter(this);
        mAnim.setDuration(kHoverMs);
        mAnim.setEasingCurve(QEasingCurve::OutCubic);
        connect(&mAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) {
            mT = v.toReal();
            mRepaint->update();
        });
    }

    qreal value() const { return mT; }

protected:
    bool eventFilter(QObject*, QEvent* e) override
    {
        if (e->type() == QEvent::Enter || e->type() == QEvent::Leave)
        {
            mAnim.stop();
            mAnim.setStartValue(mT);
            mAnim.setEndValue(e->type() == QEvent::Enter ? 1.0 : 0.0);
            mAnim.start();
        }
        return false;
    }

private:
    QWidget* mRepaint;
    QVariantAnimation mAnim;
    qreal mT = 0;
};

/** An image that zooms in a little while the card holding it is hovered. */
class ZoomImage : public QWidget
{
public:
    ZoomImage(const QPixmap& pix, QSize size, qreal radius, QWidget* card)
        : QWidget(card), mPix(pix), mRadius(radius), mHover(new HoverEase(card, this))
    {
        setFixedSize(size);
        setAttribute(Qt::WA_TransparentForMouseEvents);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        drawZoomed(p, QRectF(rect()), mPix, mRadius, 1 + kHoverZoom * mHover->value());
    }

private:
    QPixmap mPix;
    qreal mRadius;
    HoverEase* mHover;
};

/** An example or sample as a card: thumbnail, title and the start of its description, with a badge on samples to download. */
class ExampleCard : public QStyledItemDelegate
{
public:
    static constexpr QSize kSize{240, 210};
    static constexpr int kThumbHeight = 135;

    explicit ExampleCard(QAbstractItemView* view) : QStyledItemDelegate(view), mView(view)
    {
        view->viewport()->installEventFilter(this);
        mAnim.setDuration(kHoverMs);
        mAnim.setEasingCurve(QEasingCurve::OutCubic);
        connect(&mAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant& v) {
            mT = v.toReal();
            mView->viewport()->update();
        });
    }

    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override { return kSize; }

    void paint(QPainter* p, const QStyleOptionViewItem& opt, const QModelIndex& index) const override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        const QRectF card = QRectF(opt.rect).adjusted(0.5, 0.5, -0.5, -0.5);
        const bool selected = opt.state & QStyle::State_Selected, hover = opt.state & QStyle::State_MouseOver;
        QPainterPath shape;
        shape.addRoundedRect(card, kCardRadius, kCardRadius);
        p->fillPath(shape, themeColor(hover && !selected ? "hover" : "base"));

        const QRect thumb(opt.rect.left(), opt.rect.top(), opt.rect.width(), kThumbHeight);
        p->save();
        p->setClipPath(shape);
        const QPixmap pix = index.data(Qt::DecorationRole).value<QPixmap>();
        if (pix.isNull())
            p->fillRect(thumb, themeColor("altBase"));
        else
        {
            p->setRenderHint(QPainter::SmoothPixmapTransform);
            const qreal zoom = 1 + kHoverZoom * (QPersistentModelIndex(index) == mHover ? mT : 0.0);
            const qreal f = std::max(qreal(thumb.width()) / pix.width(), qreal(thumb.height()) / pix.height()) * zoom;
            const QSizeF crop(thumb.width() / f, thumb.height() / f);
            p->drawPixmap(QRectF(thumb), pix, QRectF(QPointF((pix.width() - crop.width()) / 2, (pix.height() - crop.height()) / 2), crop));
        }
        p->restore();

        if (const QString badge = index.data(kBadgeRole).toString(); !badge.isEmpty())
        {
            QFont f = opt.font;
            f.setPointSizeF(f.pointSizeF() * 0.85);
            f.setBold(true);
            const QFontMetrics bm(f);
            const qreal w = bm.horizontalAdvance(badge) + 14, h = bm.height() + 6;
            const QRectF pill(thumb.right() - 8 - w, thumb.top() + 8, w, h);
            p->setPen(Qt::NoPen);
            p->setBrush(QColor(0, 0, 0, 170));
            p->drawRoundedRect(pill, h / 2, h / 2);
            p->setFont(f);
            p->setPen(Qt::white);
            p->drawText(pill, Qt::AlignCenter, badge);
        }

        QRect text = opt.rect.adjusted(10, kThumbHeight + 8, -10, -8);
        QFont title = opt.font;
        title.setBold(true);
        p->setFont(title);
        p->setPen(themeColor("text"));
        const int titleHeight = p->fontMetrics().height();
        p->drawText(text.left(), text.top(), text.width(), titleHeight, Qt::AlignLeft | Qt::AlignVCenter,
                    p->fontMetrics().elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight, text.width()));
        text.setTop(text.top() + titleHeight + 2);
        p->setFont(opt.font);
        p->setPen(themeColor("dimText"));
        // Whole lines only, with the last one elided, so the text never runs past the card.
        const QFontMetrics fm = p->fontMetrics();
        const int lines = std::max(1, text.height() / fm.lineSpacing());
        QString rest = index.data(kDescriptionRole).toString();
        for (int i = 0; i < lines && !rest.isEmpty(); ++i)
        {
            QString line;
            if (i == lines - 1)
                line = fm.elidedText(rest, Qt::ElideRight, text.width());
            else
            {
                int n = rest.size();
                while (n > 0 && fm.horizontalAdvance(rest.left(n)) > text.width())
                    n = rest.lastIndexOf(' ', n - 1) > 0 ? rest.lastIndexOf(' ', n - 1) : n - 1;
                line = rest.left(std::max(n, 1));
            }
            p->drawText(text.left(), text.top() + i * fm.lineSpacing(), text.width(), fm.lineSpacing(), Qt::AlignLeft | Qt::AlignVCenter, line);
            rest = rest.mid(line.size()).trimmed();
        }

        p->setPen(selected ? QPen(brandInk(), 2.0) : QPen(cardEdge(), 1.0));
        p->setBrush(Qt::NoBrush);
        p->drawPath(shape);
        p->restore();
    }

protected:
    bool eventFilter(QObject* obj, QEvent* e) override
    {
        if (e->type() == QEvent::MouseMove || e->type() == QEvent::Leave)
        {
            const QModelIndex at = e->type() == QEvent::MouseMove ? mView->indexAt(static_cast<QMouseEvent*>(e)->position().toPoint()) : QModelIndex();
            if (QPersistentModelIndex(at) != mHover)
            {
                mHover = at;
                mAnim.stop();
                mT = 0;
                if (at.isValid())
                {
                    mAnim.setStartValue(0.0);
                    mAnim.setEndValue(1.0);
                    mAnim.start();
                }
                mView->viewport()->update();
            }
        }
        (void)obj;
        return false;
    }

private:
    QAbstractItemView* mView;
    QPersistentModelIndex mHover;
    QVariantAnimation mAnim;
    qreal mT = 0;
};

/** A recent scene: its thumbnail, then the name and format over the folder and age. */
class RecentRow : public QStyledItemDelegate
{
public:
    static constexpr int kHeight = 56;
    static constexpr QSize kThumb{64, 36};

    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& opt, const QModelIndex&) const override { return {opt.rect.width(), kHeight}; }

    void paint(QPainter* p, const QStyleOptionViewItem& opt, const QModelIndex& index) const override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        const QRect r = opt.rect.adjusted(0, 1, 0, -1);
        if (index.data(kPathRole).toString().isEmpty())
        {
            p->setPen(themeColor("dimText"));
            p->drawText(r.adjusted(10, 0, -10, 0), Qt::AlignLeft | Qt::AlignVCenter, index.data(Qt::DisplayRole).toString());
            p->restore();
            return;
        }
        const bool selected = opt.state & QStyle::State_Selected, hover = opt.state & QStyle::State_MouseOver;
        if (selected || hover)
        {
            p->setPen(Qt::NoPen);
            p->setBrush(themeColor(selected ? "hover" : "base"));
            p->drawRoundedRect(QRectF(r), kCardRadius, kCardRadius);
        }

        const QRect thumb(r.left() + 6, r.center().y() - kThumb.height() / 2 + 1, kThumb.width(), kThumb.height());
        const QPixmap pix = index.data(kThumbRole).value<QPixmap>();
        if (pix.isNull())
        {
            p->setPen(Qt::NoPen);
            p->setBrush(themeColor("altBase"));
            p->drawRoundedRect(QRectF(thumb), 4, 4);
            const int s = 16;
            icon("cube").paint(p, QRect(thumb.center().x() - s / 2 + 1, thumb.center().y() - s / 2 + 1, s, s), Qt::AlignCenter, QIcon::Disabled);
        }
        else
            p->drawPixmap(thumb.topLeft(), roundedThumb(pix, kThumb, 4, p->device()->devicePixelRatioF()));

        const QRect text = r.adjusted(thumb.right() - r.left() + 12, 9, -10, -9);
        const QColor main = themeColor(selected ? "brightText" : "text");
        const QColor dim = themeColor("dimText");
        const int half = text.height() / 2;
        const QRect top(text.left(), text.top(), text.width(), half);
        const QRect bottom(text.left(), text.top() + half, text.width(), text.height() - half);
        const QFontMetrics fm(opt.font);

        int badgeWidth = 0;
        if (const QString format = index.data(kFormatRole).toString(); !format.isEmpty())
        {
            QFont smallFont = opt.font;
            smallFont.setPointSizeF(opt.font.pointSizeF() * 0.8);
            const QFontMetrics sm(smallFont);
            badgeWidth = sm.horizontalAdvance(format) + 10;
            const QRectF pill(top.right() - badgeWidth, top.center().y() - (sm.height() + 2) / 2.0, badgeWidth, sm.height() + 2);
            p->setPen(Qt::NoPen);
            p->setBrush(themeColor("altBase"));
            p->drawRoundedRect(pill, 3, 3);
            p->setPen(dim);
            p->setFont(smallFont);
            p->drawText(pill, Qt::AlignCenter, format);
            badgeWidth += 8;
        }
        p->setFont(opt.font);
        p->setPen(main);
        p->drawText(top.adjusted(0, 0, -badgeWidth, 0), Qt::AlignLeft | Qt::AlignVCenter,
                    fm.elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight, top.width() - badgeWidth));

        const QString age = index.data(kAgeRole).toString();
        const int ageWidth = age.isEmpty() ? 0 : fm.horizontalAdvance(age) + 12;
        p->setPen(dim);
        p->drawText(bottom, Qt::AlignRight | Qt::AlignVCenter, age);
        p->drawText(bottom.adjusted(0, 0, -ageWidth, 0), Qt::AlignLeft | Qt::AlignVCenter,
                    fm.elidedText(index.data(kFolderRole).toString(), Qt::ElideLeft, bottom.width() - ageWidth));
        p->restore();
    }
};

/** One group's cards: as tall as its cards, so the welcome column scrolls the groups as one. */
class ExampleGroupList : public QListWidget
{
public:
    using QListWidget::QListWidget;

protected:
    void wheelEvent(QWheelEvent* e) override { e->ignore(); }
};

/** The welcome column's groups, in the order they show: the id samples name as their category, and the header. */
constexpr std::pair<const char*, const char*> kExampleGroups[] = {{"assets", "Assets"}, {"scenes", "Scenes"}, {"captures", "Captures"}, {"features", "Features"}};
constexpr const char* kCollapsedGroupsPref = "/welcomeCollapsedGroups";

QString qpath(const fs::path& p)
{
    return QString::fromStdWString(p.wstring());
}

/** The last two folders of a path, enough to tell scenes apart; the full path is in the row's tooltip. */
QString shortFolder(const fs::path& dir)
{
    const fs::path parent = dir.parent_path();
    if (dir.filename().empty() || parent.filename().empty())
        return qpath(dir);
    return qpath(parent.filename()) + "/" + qpath(dir.filename());
}

QString when(int64_t unixSeconds)
{
    if (!unixSeconds)
        return "-";
    return QDateTime::fromSecsSinceEpoch(unixSeconds).toString("yyyy-MM-dd  hh:mm:ss");
}

/** "Just now", "5 minutes ago", "3 hours ago", "Yesterday", a weekday within the week, then "Oct 22" or "Oct 22, 2025". */
QString relativeWhen(const QDateTime& t, const QDateTime& now)
{
    const qint64 secs = t.secsTo(now);
    const qint64 days = t.date().daysTo(now.date());
    auto count = [](qint64 n, const char* unit) { return QString("%1 %2%3 ago").arg(n).arg(unit).arg(n == 1 ? "" : "s"); };
    if (secs < 60)
        return "Just now";
    if (days == 0)
        return secs < 3600 ? count(secs / 60, "minute") : count(secs / 3600, "hour");
    if (days == 1)
        return "Yesterday";
    if (days < 7)
        return QLocale().dayName(t.date().dayOfWeek());
    return QLocale().toString(t.date(), t.date().year() == now.date().year() ? "MMM d" : "MMM d, yyyy");
}

QString historyKindLabel(history::Kind k)
{
    switch (k)
    {
    case history::Kind::Autosave:
        return "Autosave";
    case history::Kind::Emergency:
        return "Emergency save";
    case history::Kind::Unsaved:
        return "Unsaved";
    case history::Kind::Backup:
        return "Backup";
    case history::Kind::Increment:
        return "Increment";
    case history::Kind::Revision:
        return "Source control";
    }
    return {};
}

/** The recent scenes: one column of two-line rows, no header or grid lines. */
QTreeWidget* makeRecentList(QWidget* parent)
{
    auto* list = new QTreeWidget(parent);
    list->setObjectName("startupRecent");
    list->setColumnCount(1);
    list->setHeaderHidden(true);
    list->setRootIsDecorated(false);
    list->setUniformRowHeights(true);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setFrameShape(QFrame::NoFrame);
    list->setMouseTracking(true);
    list->setItemDelegate(new RecentRow(list));
    list->setStyleSheet("QTreeWidget#startupRecent { background: transparent; }"
                        "QTreeWidget#startupRecent::item, QTreeWidget#startupRecent::item:selected,"
                        "QTreeWidget#startupRecent::item:hover { background: transparent; border: none; }");
    list->viewport()->setAutoFillBackground(false);
    return list;
}

QTreeWidget* makeList(QWidget* parent, const QStringList& headers)
{
    auto* list = new QTreeWidget(parent);
    list->setHeaderLabels(headers);
    list->setRootIsDecorated(false);
    list->setUniformRowHeights(true);
    list->setAlternatingRowColors(true);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->header()->setStretchLastSection(true);
    return list;
}
} // namespace

void openCrashReport(const fs::path& dir)
{
    QDesktopServices::openUrl(QUrl::fromLocalFile(qpath(dir / "report.txt")));
}

void openCrashFolder(const fs::path& dir)
{
    std::error_code ec;
    fs::create_directories(dir, ec);
    QDesktopServices::openUrl(QUrl::fromLocalFile(qpath(dir)));
}

void copyCrashReport(const fs::path& dir)
{
    std::string text = crash::readText(dir / "report.txt");
    QGuiApplication::clipboard()->setText(QString::fromUtf8(text.data(), qsizetype(text.size())));
}

RecoveryDialog::RecoveryDialog(const std::vector<io::recovery::Candidate>& candidates, const fs::path& crashReport, QWidget* parent)
    : QDialog(parent), mCandidates(candidates)
{
    setWindowTitle(crashReport.empty() ? "Recover Unsaved Work" : "Lila Crashed");
    auto* layout = new QVBoxLayout(this);

    if (!crashReport.empty())
    {
        std::string summary = crash::reportSummary(crashReport);
        const std::string prefix = "Lila crashed: ";
        if (summary.starts_with(prefix))
            summary = summary.substr(prefix.size());
        auto* title = new QLabel("<b>Lila crashed last time.</b>", this);
        layout->addWidget(title);
        auto* what = new QLabel(QString::fromStdString(summary), this);
        what->setWordWrap(true);
        what->setTextInteractionFlags(Qt::TextSelectableByMouse);
        layout->addWidget(what);
        auto* row = new QHBoxLayout();
        auto* open = new QPushButton("Open Crash Report", this);
        auto* folder = new QPushButton("Open Crash Folder", this);
        auto* copy = new QPushButton("Copy Crash Report", this);
        copy->setToolTip("Everything a developer needs to see what crashed, ready to paste into a bug report or a chat");
        auto* report = new QPushButton("Report Crash...", this);
        report->setToolTip("Sends this crash to the Lila issue tracker, with its report attached privately");
        auto* copied = new QLabel(this);
        row->addWidget(report);
        row->addWidget(open);
        row->addWidget(folder);
        row->addWidget(copy);
        row->addWidget(copied);
        row->addStretch(1);
        layout->addLayout(row);
        auto* queued = new QLabel("The report opens when you close this.", this);
        queued->hide();
        layout->addWidget(queued);
        connect(report, &QPushButton::clicked, this, [this, crashReport, report, queued] {
            auto* window = qobject_cast<QMainWindow*>(parentWidget());
            if (!window)
                return;
            issueReport::showCrash(window, crashReport);
            report->setEnabled(false);
            queued->show();
        });
        connect(open, &QPushButton::clicked, this, [crashReport] { openCrashReport(crashReport); });
        connect(folder, &QPushButton::clicked, this, [crashReport] { openCrashFolder(crashReport); });
        connect(copy, &QPushButton::clicked, this, [crashReport, copied] {
            copyCrashReport(crashReport);
            copied->setText("Copied.");
        });
        layout->addSpacing(8);
    }

    if (candidates.empty())
    {
        auto* buttons = new QHBoxLayout();
        auto* close = new QPushButton("Close", this);
        close->setDefault(true);
        buttons->addStretch(1);
        buttons->addWidget(close);
        layout->addLayout(buttons);
        connect(close, &QPushButton::clicked, this, [this] { finish(Choice::Discard); });
        resize(640, 0);
        return;
    }

    QString intro = candidates.size() == 1 ? "This scene has unsaved work:" : "These scenes have unsaved work:";
    if (crashReport.empty())
        intro = "Lila did not shut down cleanly. " + intro;
    layout->addWidget(new QLabel(intro, this));

    mList = makeList(this, {"Scene", "Folder", "Recovered from", "Recovered at", "Saved file at"});
    for (size_t i = 0; i < candidates.size(); ++i)
    {
        const auto& c = candidates[i];
        auto* item = new QTreeWidgetItem(mList);
        item->setText(0, c.scene.empty() ? QString("untitled") : qpath(c.scene.filename()));
        item->setText(1, c.scene.empty() ? QString() : qpath(c.scene.parent_path()));
        item->setText(2, historyKindLabel(c.kind));
        item->setText(3, when(c.fileTime));
        item->setText(4, c.savedTime ? when(c.savedTime) : QString("never saved"));
        item->setToolTip(2, qpath(c.file));
        item->setData(0, kPathRole, int(i));
    }
    for (int col = 0; col < 5; ++col)
        mList->resizeColumnToContents(col);
    mList->setCurrentItem(mList->topLevelItem(0));
    layout->addWidget(mList, 1);
    if (candidates.size() > 1)
        layout->addWidget(new QLabel("Lila opens one scene at a time. The others stay available under File > Versions.", this));

    auto* buttons = new QHBoxLayout();
    auto* discard = new QPushButton("Discard", this);
    discard->setToolTip("Keep the saved files as they are. The recovered versions stay under File > Recovered Scenes.");
    mOpenSaved = new QPushButton("Open Saved", this);
    mOpenSaved->setToolTip("Open the last saved version of the selected scene");
    auto* recover = new QPushButton("Recover", this);
    recover->setToolTip("Open the recovered version as unsaved changes to the scene; Save writes the real file");
    recover->setDefault(true);
    buttons->addWidget(discard);
    buttons->addStretch(1);
    buttons->addWidget(mOpenSaved);
    buttons->addWidget(recover);
    layout->addLayout(buttons);

    connect(discard, &QPushButton::clicked, this, [this] { finish(Choice::Discard); });
    connect(mOpenSaved, &QPushButton::clicked, this, [this] { finish(Choice::OpenSaved); });
    connect(recover, &QPushButton::clicked, this, [this] { finish(Choice::Recover); });
    connect(mList, &QTreeWidget::itemActivated, this, [this] { finish(Choice::Recover); }, Qt::QueuedConnection);
    connect(mList, &QTreeWidget::currentItemChanged, this, [this] { mOpenSaved->setEnabled(selected().savedTime != 0); });
    mOpenSaved->setEnabled(selected().savedTime != 0);
    resize(760, 300);
}

const io::recovery::Candidate& RecoveryDialog::selected() const
{
    QTreeWidgetItem* item = mList->currentItem();
    int i = item ? item->data(0, kPathRole).toInt() : 0;
    return mCandidates[size_t(std::clamp(i, 0, int(mCandidates.size()) - 1))];
}

void RecoveryDialog::finish(Choice c)
{
    mChoice = c;
    accept();
}

namespace
{
constexpr int kRecentWidth = 320;
/** The locale's long date without the weekday, which the cards have no room for. */
QString cardDate(const QDate& d)
{
    static const QRegularExpression weekday(R"(dddd[,.]?\s*)");
    return QLocale().toString(d, QLocale().dateFormat(QLocale::LongFormat).remove(weekday));
}

/** News, the showcase and the changelog share this column width. */
constexpr int kMiddleWidth = 520;
constexpr QSize kShowcaseSize{kMiddleWidth, 190};
/** News items shown at once; the arrows step a page at a time. */
constexpr size_t kNewsPage = 2;

/** The Essentials link: a card at the top of the middle column, beside the support card. */
QPixmap tintedIcon(const QString& name, const QColor& color, int size, qreal dpr);

class EssentialsCard : public QFrame
{
public:
    EssentialsCard(std::function<void()> open, QWidget* parent) : QFrame(parent), mOpen(std::move(open))
    {
        setObjectName("essentialsCard");
        setCursor(Qt::PointingHandCursor);
        setToolTip("Open the Essentials: the first things to learn in Lila");
        auto* row = new QHBoxLayout(this);
        row->setContentsMargins(14, 12, 14, 12);
        row->setSpacing(12);
        auto* book = new QLabel(this);
        book->setPixmap(tintedIcon("book", brandInk(), 22, devicePixelRatioF()));
        row->addWidget(book);
        auto* text = new QVBoxLayout;
        text->setSpacing(1);
        auto* lead = new QLabel("New to Lila?", this);
        lead->setObjectName("newsMeta");
        auto* action = new QLabel("Read the Essentials", this);
        action->setObjectName("newsTitle");
        text->addWidget(lead);
        text->addWidget(action);
        row->addLayout(text, 1);
        auto* arrow = new QLabel(this);
        arrow->setPixmap(tintedIcon("arrow-right", brandInk(), 16, devicePixelRatioF()));
        row->addWidget(arrow);
    }

protected:
    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton && mOpen)
            mOpen();
    }

private:
    std::function<void()> mOpen;
};

/**
 * The welcome page's Learn strip: up to three lessons, one in progress first, each with Start or Resume. Null when no
 * lesson is installed.
 */
QWidget* makeLearnStrip(QWidget* parent, int width, std::function<void(const std::string&, bool)> start)
{
    std::vector<const learn::Lesson*> lessons = learn::library::all();
    if (lessons.empty())
        return nullptr;
    std::ranges::stable_sort(lessons, [](const learn::Lesson* a, const learn::Lesson* b) {
        auto rank = [](const learn::Lesson* l) {
            if (learn::progress::started(l->id) && !learn::progress::finished(l->id))
                return 0;
            return l->id == apprentice::kFirstLesson ? 1 : 2;
        };
        return rank(a) < rank(b);
    });
    auto* strip = new QWidget(parent);
    auto* v = new QVBoxLayout(strip);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(4);
    for (size_t i = 0; i < lessons.size() && i < 3; ++i)
    {
        const learn::Lesson& l = *lessons[i];
        const bool started = learn::progress::started(l.id), finished = learn::progress::finished(l.id);
        auto* row = new QHBoxLayout;
        row->setSpacing(8);
        auto* text = new QVBoxLayout;
        text->setSpacing(0);
        auto* title = new QLabel(QString::fromStdString(l.title), strip);
        title->setObjectName("newsTitle");
        text->addWidget(title);
        QString meta = l.minutes > 0 ? QString("About %1 min").arg(l.minutes) : QString();
        if (started && !finished)
            meta = QString("%1 of %2 steps done").arg(learn::progress::stepsDone(l)).arg(l.stepCount());
        else if (finished)
            meta = "Finished";
        auto* metaLabel = new QLabel(meta, strip);
        metaLabel->setObjectName("newsMeta");
        text->addWidget(metaLabel);
        row->addLayout(text, 1);
        const bool resume = started && !finished;
        auto* go = new QPushButton(resume ? "Resume" : "Start", strip);
        go->setCursor(Qt::PointingHandCursor);
        const std::string id = l.id;
        QObject::connect(go, &QPushButton::clicked, strip, [start, id, resume] { start(id, resume); });
        row->addWidget(go);
        v->addLayout(row);
    }
    strip->setFixedWidth(width);
    return strip;
}

/**
 * The welcome page's title row: the app icon, name, stage and roadmap link on the left; New Scene, Open and close on the
 * right, so starting work is the first thing on the page.
 */
QWidget* makeWelcomeHeader(QWidget* parent, QPushButton* newScene, QPushButton* browse, QPushButton* lesson, QToolButton*& close)
{
    auto* header = new QWidget(parent);
    auto* row = new QHBoxLayout(header);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(12);
    auto* icon = new QLabel(header);
    icon->setPixmap(qApp->windowIcon().pixmap(QSize(32, 32), header->devicePixelRatioF()));
    row->addWidget(icon);
    auto* title = new QLabel("Lila", header);
    title->setObjectName("startupWelcome");
    row->addWidget(title);
    auto* stage = new QLabel("Alpha", header);
    stage->setObjectName("welcomeStage");
    row->addWidget(stage, 0, Qt::AlignVCenter);
    auto* ready = new QPushButton(QString::fromUtf8("What's ready  →"), header);
    ready->setObjectName("welcomeRoadmap");
    ready->setCursor(Qt::PointingHandCursor);
    ready->setToolTip("Opens the roadmap: what is ready for feedback, what is in development and what is planned.");
    QObject::connect(ready, &QPushButton::clicked, ready, [] { featureStatus::openRoadmap(); });
    row->addWidget(ready, 0, Qt::AlignVCenter);
    if (apprentice::firstLessonInstalled())
    {
        auto* start = new QPushButton(QString::fromUtf8("Getting started  →"), header);
        start->setObjectName("welcomeRoadmap");
        start->setCursor(Qt::PointingHandCursor);
        start->setToolTip("How do you want to start: a lesson, a sample scene or an empty scene, and whose keys to use.");
        QObject::connect(start, &QPushButton::clicked, start, [start] {
            if (QWidget* page = start->window())
                page->close();
            actions::run("help.apprentice.startPage");
        });
        row->addWidget(start, 0, Qt::AlignVCenter);
    }
    row->addStretch(1);
    newScene->setObjectName("welcomePrimary");
    for (QPushButton* b : {newScene, browse})
    {
        b->setMinimumSize(120, 34);
        b->setCursor(Qt::PointingHandCursor);
    }
    browse->setObjectName("welcomeOpen");
    if (lesson)
    {
        lesson->setObjectName("welcomeOpen");
        lesson->setMinimumSize(120, 34);
        lesson->setCursor(Qt::PointingHandCursor);
        row->addWidget(lesson);
    }
    row->addWidget(browse);
    row->addWidget(newScene);
    row->addSpacing(4);
    close = new QToolButton(header);
    close->setObjectName("welcomeClose");
    close->setIcon(ui::icon("x"));
    close->setAutoRaise(true);
    close->setToolTip("Close (Esc)");
    row->addWidget(close, 0, Qt::AlignVCenter);
    return header;
}

/**
 * A news item as a slim card: its 16:9 banner beside the title and text; a click opens its link. fresh marks an item the
 * user had not seen before this showing. With more than one item, arrows and a count in the corner step through them
 * (step gets -1 or +1); the card keeps one height throughout.
 */
class NewsCard : public QFrame
{
public:
    static constexpr QSize kBanner{240, 135};

    NewsCard(const news::Item& item, bool fresh, int index, int count, const std::function<void(int)>& step, QWidget* parent)
        : QFrame(parent), mUrl(QString::fromStdString(item.url))
    {
        setObjectName("newsCard");
        if (!mUrl.isEmpty())
        {
            setCursor(Qt::PointingHandCursor);
            setToolTip(mUrl);
        }
        auto* row = new QHBoxLayout(this);
        row->setContentsMargins(1, 1, 16, 1);
        row->setSpacing(16);
        row->addWidget(new ZoomImage(QPixmap(news::imageFile(item)), kBanner, kCardRadius - 1, this), 0, Qt::AlignTop);
        mText = new QVBoxLayout;
        mText->setContentsMargins(0, 12, 0, 12);
        mText->setSpacing(3);
        row->addLayout(mText, 1);

        static const std::map<std::string, QString> kTags = {{"release", "Release"}, {"tutorial", "Tutorial"}};
        QStringList meta;
        if (auto it = kTags.find(item.type); it != kTags.end())
            meta << it->second;
        if (!item.date.empty())
            meta << cardDate(QDate::fromString(QString::fromStdString(item.date), Qt::ISODate));
        if (!item.author.empty())
            meta << QString::fromStdString(item.author);
        auto* top = new QHBoxLayout;
        top->setSpacing(2);
        mText->addLayout(top);
        if (fresh)
        {
            auto* label = new QLabel("New", this);
            label->setObjectName("newsFresh");
            top->addWidget(label);
            top->addSpacing(6);
        }
        auto* metaLabel = new QLabel(meta.join("  ·  "), this);
        metaLabel->setObjectName("newsMeta");
        top->addWidget(metaLabel, 1);
        if (count > 1)
        {
            auto arrow = [&](const char* name, const QString& tip, int by) {
                auto* b = new QToolButton(this);
                b->setIcon(icon(name));
                b->setToolTip(tip);
                b->setAutoRaise(true);
                b->setCursor(Qt::ArrowCursor);
                connect(b, &QToolButton::clicked, this, [step, by] { step(by); });
                return b;
            };
            QToolButton* prev = arrow("chevron-left", "Newer", -1);
            QToolButton* next = arrow("chevron-right", "Older", 1);
            prev->setEnabled(index > 0);
            next->setEnabled(index + 1 < count);
            auto* position = new QLabel(QString("%1 / %2").arg(index + 1).arg(count), this);
            position->setObjectName("newsMeta");
            top->addWidget(prev);
            top->addWidget(position);
            top->addWidget(next);
        }
        addText(QString::fromStdString(item.title), "newsTitle");
        addText(QString::fromStdString(item.body), "newsBody");
        mText->addStretch(1);
        setFixedHeight(kBanner.height() + 2);
    }

protected:
    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton && !mUrl.isEmpty())
            QDesktopServices::openUrl(QUrl(mUrl));
    }

private:
    void addText(const QString& text, const char* name)
    {
        if (text.isEmpty())
            return;
        auto* label = new QLabel(text, this);
        label->setObjectName(name);
        label->setWordWrap(true);
        mText->addWidget(label);
    }

    QString mUrl;
    QVBoxLayout* mText = nullptr;
};

/**
 * A showcase entry: the art fills the card, with its title and artist over the bottom edge. A click opens the entry's
 * link, or the artist's page when it has none.
 */
class ShowcaseCard : public QWidget
{
public:
    ShowcaseCard(const news::Item& item, const QPixmap& art, QSize size, QWidget* parent)
        : QWidget(parent), mArt(art), mTitle(QString::fromStdString(item.title)),
          mUrl(QString::fromStdString(item.url.empty() ? item.authorUrl : item.url))
    {
        setObjectName("showcaseCard");
        setFixedSize(size);
        setAttribute(Qt::WA_Hover);
        mBy = item.author.empty() ? QString::fromStdString(item.body) : "by " + QString::fromStdString(item.author);
        if (!item.author.empty())
            setToolTip(QString::fromStdString(item.body));
        if (!mUrl.isEmpty())
            setCursor(Qt::PointingHandCursor);
        mHover = new HoverEase(this, this);
    }

protected:
    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton && !mUrl.isEmpty())
            QDesktopServices::openUrl(QUrl(mUrl));
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        drawZoomed(p, QRectF(rect()), mArt, kCardRadius, 1 + kHoverZoom * mHover->value());

        // A dark fade under the caption so white text reads over any art.
        QPainterPath shape;
        shape.addRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), kCardRadius, kCardRadius);
        QLinearGradient fade(0, height() * 0.35, 0, height());
        fade.setColorAt(0, QColor(0, 0, 0, 0));
        fade.setColorAt(1, QColor(0, 0, 0, 200));
        p.fillPath(shape, fade);

        QFont badge = font();
        badge.setPointSizeF(badge.pointSizeF() * 0.85);
        badge.setBold(true);
        const QFontMetrics bm(badge);
        const qreal bw = bm.horizontalAdvance("Showcase") + 14, bh = bm.height() + 6;
        const QRectF pill(8, 8, bw, bh);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 170));
        p.drawRoundedRect(pill, bh / 2, bh / 2);
        p.setFont(badge);
        p.setPen(Qt::white);
        p.drawText(pill, Qt::AlignCenter, "Showcase");

        const QRect text = rect().adjusted(12, 0, -12, -9);
        p.setFont(font());
        p.setPen(QColor(255, 255, 255, 200));
        const QFontMetrics sm = p.fontMetrics();
        p.drawText(text, Qt::AlignLeft | Qt::AlignBottom, sm.elidedText(mBy, Qt::ElideRight, text.width()));
        QFont title = font();
        title.setPointSizeF(title.pointSizeF() * 1.1);
        title.setBold(true);
        p.setFont(title);
        p.setPen(Qt::white);
        p.drawText(text.adjusted(0, 0, 0, -sm.height() - 1), Qt::AlignLeft | Qt::AlignBottom,
                   p.fontMetrics().elidedText(mTitle, Qt::ElideRight, text.width()));

        p.setPen(QPen(cardEdge(), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawPath(shape);
    }

private:
    HoverEase* mHover = nullptr;
    QPixmap mArt;
    QString mTitle;
    QString mBy;
    QString mUrl;
};

/** The bullet before a change on the changelog card. */
class ChangeBullet : public QWidget
{
public:
    static constexpr int kWidth = 16;

    ChangeBullet(bool fix, QWidget* parent) : QWidget(parent), mFix(fix) { setFixedWidth(kWidth); }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        paintChangeMark(p, QPointF(4.0, height() / 2.0), mFix);
    }

private:
    bool mFix;
};

/** "8 more updates  ·  10 bug fixes  ·  Full changelog  →", each count in its kind's colour. */
QString changelogFooter(int updates, int fixes)
{
    QStringList parts;
    auto add = [&parts](int count, const char* one, const char* many, const char* token) {
        if (count > 0)
            parts << QString("<span style=\"color: %1;\">%2 %3%4</span>")
                         .arg(themeColor(token).name())
                         .arg(count)
                         .arg(parts.isEmpty() ? "more " : "", count == 1 ? one : many);
    };
    add(updates, "update", "updates", "issueInfo");
    add(fixes, "bug fix", "bug fixes", "issueWarning");
    parts << QString::fromUtf8("Full changelog&nbsp; →");
    return parts.join(QString::fromUtf8("&nbsp; ·&nbsp; "));
}

/**
 * The newest changelog sections under one heading: each release's version and date over its first changes, kShown
 * changes in all so a hotfix with one line still fills the card. The footer counts what those releases leave out. A click opens the release notes.
 */
class ChangelogCard : public QFrame
{
public:
    static constexpr int kShown = 5;

    ChangelogCard(const std::vector<news::Release>& releases, std::function<void()> open, QWidget* parent)
        : QFrame(parent), mOpen(std::move(open))
    {
        setObjectName("newsCard");
        setCursor(Qt::PointingHandCursor);
        setToolTip("Open the release notes");
        auto* column = new QVBoxLayout(this);
        column->setContentsMargins(16, 12, 16, 12);
        column->setSpacing(4);
        auto* title = new QLabel("What's New", this);
        title->setObjectName("newsTitle");
        column->addWidget(title);

        // Changes are one line each, so the card's height is known before it is laid out.
        const int lineWidth = kMiddleWidth - 32 - ChangeBullet::kWidth;
        int left = kShown, moreUpdates = 0, moreFixes = 0;
        for (const news::Release& release : releases)
        {
            const int shown = std::min(int(release.changes.size()), left);
            if (shown == 0)
                continue;
            column->addSpacing(4);
            auto* head = new QHBoxLayout;
            head->setSpacing(8);
            auto* version = new QLabel(QString::fromStdString(release.version), this);
            version->setObjectName("changelogVersion");
            head->addWidget(version);
            if (const QDate d = QDate::fromString(QString::fromStdString(release.date), Qt::ISODate); d.isValid())
            {
                auto* date = new QLabel(cardDate(d), this);
                date->setObjectName("newsMeta");
                head->addWidget(date);
            }
            head->addStretch();
            column->addLayout(head);
            column->addSpacing(2);
            for (int i = 0; i < shown; ++i)
            {
                const news::Change& change = release.changes[size_t(i)];
                const QString text = QString::fromStdString(change.text);
                auto* row = new QHBoxLayout;
                row->setSpacing(0);
                row->addWidget(new ChangeBullet(change.fix, this));
                auto* line = new QLabel(this);
                line->setObjectName("changelogChange");
                const QString elided = line->fontMetrics().elidedText(text, Qt::ElideRight, lineWidth);
                line->setText(elided);
                if (elided != text)
                    line->setToolTip(text);
                row->addWidget(line, 1);
                column->addLayout(row);
            }
            left -= shown;
            for (size_t i = size_t(shown); i < release.changes.size(); ++i)
                ++(release.changes[i].fix ? moreFixes : moreUpdates);
        }
        column->addSpacing(4);
        auto* footer = new QLabel(changelogFooter(moreUpdates, moreFixes), this);
        // Rich text labels take clicks by default, and the card opens the notes.
        footer->setTextInteractionFlags(Qt::NoTextInteraction);
        footer->setObjectName("changelogLink");
        column->addWidget(footer);
    }

protected:
    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() == Qt::LeftButton && mOpen)
            mOpen();
    }

private:
    std::function<void()> mOpen;
};

/** The newest releases in the docs' changelog page, or none when the docs have no changelog yet. */
std::vector<news::Release> latestChangelogReleases()
{
    const std::optional<docs::Root> root = docs::currentRoot();
    if (!root)
        return {};
    QFile f(QString::fromStdWString((root->dir / "docs" / "changelog.md").wstring()));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return news::latestReleases(f.readAll().toStdString(), 3);
}

/** A tabler icon drawn in a theme colour other than the icon tint, at size logical pixels. */
QPixmap tintedIcon(const QString& name, const QColor& color, int size, qreal dpr)
{
    QFile f(QString::fromStdWString((paths::resourcesDir() / "icons" / "tabler").wstring()) + "/" + name + ".svg");
    if (!f.open(QIODevice::ReadOnly))
        return {};
    QSvgRenderer renderer(f.readAll().replace("currentColor", color.name().toLatin1()));
    QPixmap pm(QSize(size, size) * dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    renderer.render(&p, QRectF(0, 0, pm.width(), pm.height()));
    pm.setDevicePixelRatio(dpr);
    return pm;
}

/**
 * The donation card at the top of the middle column, beside Essentials. Null in the Steam build: Valve allows no off-Steam
 * donation links there.
 */
QFrame* makeSupportCard(QWidget* parent)
{
    // if (telemetry::installChannel(paths::executableDir()) == "steam")
    //     return nullptr;
    auto* card = new QFrame(parent);
    card->setObjectName("supportCard");
    auto* column = new QVBoxLayout(card);
    column->setContentsMargins(14, 12, 14, 14);
    column->setSpacing(10);

    auto* lead = new QHBoxLayout;
    lead->setSpacing(8);
    auto* heart = new QLabel(card);
    heart->setPixmap(tintedIcon("heart", QColor(0xf0, 0x5a, 0x7e), 16, card->devicePixelRatioF()));
    lead->addWidget(heart, 0, Qt::AlignVCenter);
    auto* pitch = new QLabel(QString("Lila is free. <span style=\"color: %1; font-weight: 600;\">Chip in?</span>").arg(themeColor("brightText").name()), card);
    pitch->setObjectName("newsMeta");
    lead->addWidget(pitch, 1, Qt::AlignVCenter);
    column->addLayout(lead);

    struct Link
    {
        const char* icon;
        const char* label;
        const char* url;
        const char* tip;
    };
    const Link links[] = {
        {"coffee", "Ko-fi", "https://ko-fi.com/jaredtaylor", "One-off or monthly donation on Ko-fi"},
        {"brand-github", "Sponsors", "https://github.com/sponsors/Vaei/", "One-off or monthly sponsorship on GitHub Sponsors"},
        {"brand-steam", "Steam", "https://store.steampowered.com/app/5520720/", "Buy Lila on Steam: adds achievements that teach you what's new"},
    };
    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(6);
    for (const Link& l : links)
    {
        auto* b = new QPushButton(icon(l.icon), l.label, card);
        b->setObjectName("supportLink");
        b->setFixedHeight(30);
        b->setToolTip(QString("%1\n%2").arg(l.tip, l.url));
        b->setCursor(Qt::PointingHandCursor);
        const QUrl url(l.url);
        QObject::connect(b, &QPushButton::clicked, b, [url] { QDesktopServices::openUrl(url); });
        buttons->addWidget(b, 1);
    }
    column->addLayout(buttons);
    return card;
}

/**
 * "Made possible by" with every Eternal and Mythic supporter and one Legendary, the next one each showing; a click opens
 * the credits. Null while there is no one to name.
 */
QLabel* makeMadePossibleBy(QWidget* dialog)
{
    const int rotation = PrefStore::get().value<int>("general", kCreditsRotationPref, 0);
    const std::vector<std::string> names = credits::madePossibleBy(credits::current(), rotation);
    if (names.empty())
        return nullptr;
    PrefStore::get().set("general", kCreditsRotationPref, rotation + 1);
    QStringList list;
    for (const std::string& n : names)
        list << QString::fromStdString(n).toHtmlEscaped();
    QString joined = list.size() > 1 ? list.mid(0, list.size() - 1).join(", ") + " and " + list.last() : list.first();
    // The whole line is one anchor so it clicks through to the credits like a link, without a link's colour.
    auto* label = new QLabel(QString("<a href=\"credits\" style=\"color: %1; text-decoration: none;\">Made possible by "
                                     "<span style=\"color: %2; font-weight: 600;\">%3</span></a>")
                                 .arg(themeColor("dimText").name(), themeColor("brightText").name(), joined), dialog);
    label->setObjectName("newsMeta");
    label->setToolTip("Open the credits");
    QObject::connect(label, &QLabel::linkActivated, dialog, [dialog] {
        QWidget* owner = dialog->parentWidget();
        showCredits(owner ? owner : dialog);
    });
    return label;
}

QLabel* makeHeading(QWidget* parent, const QString& text)
{
    auto* heading = new QLabel(text.toUpper(), parent);
    heading->setObjectName("startupHeading");
    QFont f = heading->font();
    f.setLetterSpacing(QFont::AbsoluteSpacing, 0.8);
    heading->setFont(f);
    return heading;
}

} // namespace

StartupDialog::StartupDialog(Hooks hooks, bool welcome, QWidget* parent) : QDialog(parent), mHooks(std::move(hooks)), mWelcome(welcome)
{
    setObjectName("startupDialog");
    // A tool window rather than a popup: popups close whenever the app loses focus.
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_DeleteOnClose);
    // The sheet is built from the current theme's colours, so the grey remapping must not theme it again.
    setProperty("lilaRawColors", true);
    auto rgba = [](QColor c, qreal alpha) {
        c.setAlphaF(float(alpha));
        return QString("rgba(%1, %2, %3, %4)").arg(c.red()).arg(c.green()).arg(c.blue()).arg(c.alpha());
    };
    const bool light = lightTheme();
    QString sheet = R"(
        QDialog#startupDialog { background: $canvas; }
        QLabel#startupTitle { color: $text; font-size: 13pt; }
        QLabel#startupWelcome { color: $bright; font-size: 18pt; font-weight: 700; }
        QLabel#startupHeading { color: $dim; font-size: 8pt; font-weight: 700; }
        QFrame#newsCard, QFrame#supportCard { background: $card; border: 1px solid $edge; border-radius: 8px; }
        QFrame#newsCard:hover { background: $raised; }
        QFrame#essentialsCard { background: qlineargradient(x1: 0, y1: 0, x2: 1, y2: 1, stop: 0 $brandSoft, stop: 1 $card);
                                border: 1px solid $brandLine; border-radius: 8px; }
        QFrame#essentialsCard:hover { background: qlineargradient(x1: 0, y1: 0, x2: 1, y2: 1, stop: 0 $brandLine, stop: 1 $raised); }
        QLabel#newsMeta, QLabel#newsBody { color: $dim; background: transparent; border: none; }
        QLabel#newsTitle { color: $bright; font-size: 11pt; font-weight: 600; background: transparent; border: none; }
        QLabel#newsFresh { color: $ink; font-weight: 700; }
        QLabel#changelogLink { color: $bright; font-weight: 600; }
        QLabel#changelogVersion { background: $updateSoft; color: $update; border-radius: 8px; padding: 1px 8px; font-weight: 600; }
        QLabel#changelogChange { color: $text; background: transparent; border: none; }
        QLabel#welcomeStage { color: $ink; background: $brandSoft; border-radius: 4px; padding: 2px 7px; font-weight: 700; }
        QPushButton#welcomeRoadmap { color: $dim; font-weight: 600; border: none; background: transparent; padding: 2px 4px; }
        QPushButton#welcomeRoadmap:hover { color: $bright; }
        QPushButton#welcomePrimary { background: $brand; color: #ffffff; font-weight: 600; border: none; border-radius: 6px; }
        QPushButton#welcomePrimary:hover { background: $brandHover; }
        QPushButton#welcomePrimary:pressed { background: $brandDown; }
        QPushButton#welcomeOpen { background: $card; border: 1px solid $edge; border-radius: 6px; }
        QPushButton#welcomeOpen:hover { background: $raised; }
        QPushButton#supportLink { background: $raised; padding: 4px 6px; border: none; border-radius: 6px; }
        QPushButton#supportLink:hover { background: $brandSoft; color: $bright; }
        QTreeWidget#startupRecent, QListWidget#welcomeExamples { activate-on-singleclick: 1; }
        QScrollArea#welcomeExamplesArea, QWidget#welcomeExampleGroups { background: transparent; }
    )";
    // Longest names first, so $brand never replaces the start of $brandSoft.
    const std::pair<const char*, QString> vars[] = {
        {"$brandHover", kBrand.lighter(112).name()},
        {"$brandDown", kBrand.darker(112).name()},
        {"$brandSoft", rgba(kBrand, light ? 0.12 : 0.22)},
        {"$brandLine", rgba(kBrand, light ? 0.35 : 0.5)},
        {"$canvas", themeColor("chrome").name()},
        {"$raised", themeColor("hover").name()},
        {"$bright", themeColor("brightText").name()},
        {"$brand", kBrand.name()},
        {"$card", themeColor("base").name()},
        {"$edge", rgba(cardEdge(), cardEdge().alphaF())},
        {"$text", themeColor("text").name()},
        {"$dim", themeColor("dimText").name()},
        {"$ink", brandInk().name()},
    };
    replaceChangeColors(sheet);
    for (const auto& [name, value] : vars)
        sheet.replace(name, value);
    setStyleSheet(sheet);
    const QColor primaryText(Qt::white);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(welcome ? 20 : 16, welcome ? 16 : 14, welcome ? 20 : 16, 12);
    // The page keeps the size it is given; fitNews drops a news card rather than letting the cards grow the window.
    if (welcome)
        layout->setSizeConstraint(QLayout::SetNoConstraint);

    mList = makeRecentList(this);
    json recent = PrefStore::get().value("general", "/recentFiles", json::array());
    const QDateTime now = QDateTime::currentDateTime();
    std::error_code ec;
    for (const json& r : recent.is_array() ? recent : json::array())
    {
        if (!r.is_string())
            continue;
        fs::path p = fs::path(r.get<std::string>());
        if (!fs::is_regular_file(p, ec))
            continue;
        const int64_t modified = history::unixTime(p);
        auto* item = new QTreeWidgetItem(mList);
        item->setText(0, qpath(p.stem()));
        item->setData(0, kFolderRole, shortFolder(p.parent_path()));
        if (const QString thumb = sceneThumbs::existing(p); !thumb.isEmpty())
            item->setData(0, kThumbRole, QPixmap(thumb));
        // Only other formats get a badge; a .lila is the usual case.
        if (const QString format = qpath(p.extension()).mid(1).toUpper(); format != "LILA")
            item->setData(0, kFormatRole, format);
        item->setData(0, kAgeRole, modified ? relativeWhen(QDateTime::fromSecsSinceEpoch(modified), now) : QString());
        item->setToolTip(0, qpath(p) + "\nModified " + when(modified));
        item->setData(0, kPathRole, qpath(p));
    }
    if (mList->topLevelItemCount() == 0)
    {
        auto* none = new QTreeWidgetItem(mList, {"No recent scenes yet"});
        none->setFlags(Qt::NoItemFlags);
    }
    else
        mList->setCurrentItem(mList->topLevelItem(0));

    auto* newScene = new QPushButton(icon("file-plus"), "New Scene", this);
    auto* browse = new QPushButton(icon("folder-open"), "Open...", this);
    const char* showPref = welcome ? kShowWelcomePref : kShowRecentPref;
    auto* show = new QCheckBox(welcome ? "Show welcome at startup" : "Show on startup", this);
    show->setChecked(PrefStore::get().value<bool>("general", showPref, true));
    connect(show, &QCheckBox::toggled, this, [showPref, welcome](bool on) {
        PrefStore::get().set("general", showPref, on);
        if (welcome && !on)
            telemetry::welcomeTurnedOff();
    });

    if (welcome)
    {
        QToolButton* close = nullptr;
        // The day-one lesson beside New Scene until it has been started once or passed over twice.
        QPushButton* lesson = nullptr;
        if (apprentice::welcomeOffersFirstLesson())
        {
            lesson = new QPushButton(icon("school"), "Make a Teddy Bear", this);
            lesson->setToolTip("A guided lesson: model, unwrap and paint a toy teddy bear in your own scene, with each step checked as you go.");
            apprentice::offered("welcome");
            auto taken = std::make_shared<bool>(false);
            connect(lesson, &QPushButton::clicked, this, [this, taken] {
                if (mHooks.mayReplaceScene && !mHooks.mayReplaceScene())
                    return;
                *taken = apprentice::startLesson(apprentice::kFirstLesson, true, false);
                reject();
            });
            connect(this, &QDialog::finished, this, [taken] {
                if (!*taken)
                    apprentice::welcomeOfferSkipped();
            });
        }
        layout->addWidget(makeWelcomeHeader(this, newScene, browse, lesson, close));
        newScene->setIcon(QIcon(tintedIcon("file-plus", primaryText, 16, devicePixelRatioF())));
        connect(close, &QToolButton::clicked, this, &QDialog::reject);
        layout->addSpacing(24);

        auto* body = new QHBoxLayout;
        body->setSpacing(24);
        layout->addLayout(body, 1);

        // Reopening a scene, the thing done most, down the left.
        auto* left = new QWidget(this);
        left->setFixedWidth(kRecentWidth);
        auto* leftLayout = new QVBoxLayout(left);
        leftLayout->setContentsMargins(0, 0, 0, 0);
        leftLayout->setSpacing(8);
        leftLayout->addWidget(makeHeading(left, "Recent"));
        leftLayout->addWidget(mList, 1);
        body->addWidget(left);

        // What's happening with Lila in the middle, examples down the right: opened in the first sessions, rarely after.
        auto* middle = new QVBoxLayout;
        middle->setSpacing(12);
        body->addLayout(middle);
        mMiddle = middle;
        middle->addWidget(makeHeading(this, "News"));
        // The two links we most want clicked, side by side above the news.
        auto* asks = new QWidget(this);
        asks->setFixedWidth(kMiddleWidth);
        auto* asksRow = new QHBoxLayout(asks);
        asksRow->setContentsMargins(0, 0, 0, 0);
        asksRow->setSpacing(12);
        asksRow->addWidget(new EssentialsCard([this] {
            reject();
            docs::open("essentials");
        }, asks), 1);
        if (QFrame* support = makeSupportCard(asks))
            asksRow->addWidget(support, 1);
        middle->addWidget(asks);
        mNews = new QWidget(this);
        mNews->setFixedWidth(kMiddleWidth);
        mNewsBand = new QVBoxLayout(mNews);
        mNewsBand->setContentsMargins(0, 0, 0, 0);
        mNewsBand->setSpacing(12);
        middle->addWidget(mNews);
        if (const std::vector<news::Release> releases = latestChangelogReleases(); !releases.empty())
            middle->addWidget(new ChangelogCard(releases, [this] { showReleaseNotes(this); }, this));
        middle->addStretch(1);

        auto* right = new QVBoxLayout;
        right->setSpacing(8);
        body->addLayout(right);
        if (QWidget* learn = lesson ? nullptr : makeLearnStrip(this, examplesWidth(1), [this](const std::string& id, bool resume) {
                if (mHooks.mayReplaceScene && !mHooks.mayReplaceScene())
                    return;
                apprentice::startLesson(id, resume, false);
                reject();
            }))
        {
            right->addWidget(makeHeading(this, "Learn"));
            right->addWidget(learn);
            right->addSpacing(8);
        }
        right->addWidget(makeHeading(this, "Examples"));

        std::map<std::string, std::vector<QListWidgetItem*>> grouped;
        mSampleList = io::samples::list();
        for (size_t i = 0; i < mSampleList.size(); ++i)
        {
            const io::samples::Sample& x = mSampleList[i];
            auto* item = new QListWidgetItem;
            item->setText(QString::fromStdString(x.name));
            item->setData(kDescriptionRole, QString::fromStdString(x.description));
            item->setToolTip("<p>" + QString::fromStdString(x.description).toHtmlEscaped() + "</p><p>" +
                             QString::fromStdString(x.credit).toHtmlEscaped() + "</p>");
            item->setData(kKindRole, int(i));
            item->setData(kSampleRole, true);
            if (!io::samples::bundled(x) && !io::samples::installed(x))
                item->setData(kBadgeRole, "Download  " + QString::fromStdString(io::samples::formatSize(x.size)));
            if (!x.thumbnail.empty())
                item->setData(Qt::DecorationRole, QPixmap(qpath(x.thumbnail)));
            grouped[x.category].push_back(item);
        }
        for (const io::examples::Example& x : io::examples::list())
        {
            auto* item = new QListWidgetItem;
            item->setText(QString::fromStdString(x.name));
            item->setData(kDescriptionRole, QString::fromStdString(x.description));
            item->setToolTip("<p>" + QString::fromStdString(x.description).toHtmlEscaped() + "</p>");
            item->setData(kKindRole, int(mExampleList.size()));
            if (!x.thumbnail.empty())
                item->setData(Qt::DecorationRole, QPixmap(qpath(x.thumbnail)));
            mExampleList.push_back(x);
            grouped["features"].push_back(item);
        }

        // A collapsible group per kind of example; which are collapsed is kept between sessions.
        auto* examplesArea = new QScrollArea(this);
        examplesArea->setObjectName("welcomeExamplesArea");
        examplesArea->setFrameShape(QFrame::NoFrame);
        examplesArea->setWidgetResizable(true);
        examplesArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        examplesArea->viewport()->setAutoFillBackground(false);
        examplesArea->verticalScrollBar()->setSingleStep(ExampleCard::kSize.height() / 3);
        auto* groups = new QWidget(examplesArea);
        groups->setObjectName("welcomeExampleGroups");
        auto* groupsLayout = new QVBoxLayout(groups);
        groupsLayout->setContentsMargins(0, 0, 0, 0);
        groupsLayout->setSpacing(2);
        const json collapsed = PrefStore::get().value("general", kCollapsedGroupsPref, json::array());
        for (const auto& [id, title] : kExampleGroups)
        {
            const std::vector<QListWidgetItem*>& items = grouped[id];
            if (items.empty())
                continue;
            auto* header = new QToolButton(groups);
            header->setText(title);
            header->setToolTip(QString("%1 %2").arg(items.size()).arg(items.size() == 1 ? "example" : "examples"));
            header->setCheckable(true);
            header->setChecked(!(collapsed.is_array() && std::ranges::find(collapsed, json(id)) != collapsed.end()));
            header->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
            header->setIcon(icon(header->isChecked() ? "chevron-down" : "chevron-right"));
            header->setIconSize(QSize(14, 14));
            header->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            controls::setRole(header, "sectionHeader");
            groupsLayout->addWidget(header);

            auto* list = new ExampleGroupList(groups);
            list->setObjectName("welcomeExamples");
            list->setViewMode(QListView::IconMode);
            list->setResizeMode(QListView::Adjust);
            list->setMovement(QListView::Static);
            list->setWrapping(true);
            list->setUniformItemSizes(true);
            list->setSpacing(6);
            list->setGridSize(ExampleCard::kSize + QSize(12, 12));
            list->setFrameShape(QFrame::NoFrame);
            list->viewport()->setAutoFillBackground(false);
            list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            list->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            list->setMouseTracking(true);
            list->setItemDelegate(new ExampleCard(list));
            for (QListWidgetItem* item : items)
                list->addItem(item);
            // One card across: as tall as its cards.
            list->setFixedHeight(list->count() * list->gridSize().height());
            list->setVisible(header->isChecked());
            groupsLayout->addWidget(list);
            mExampleLists.push_back(list);
            connect(header, &QToolButton::toggled, list, [header, list, id](bool open) {
                list->setVisible(open);
                header->setIcon(icon(open ? "chevron-down" : "chevron-right"));
                const json before = PrefStore::get().value("general", kCollapsedGroupsPref, json::array());
                json now = json::array();
                if (before.is_array())
                    for (const json& v : before)
                        if (v != json(id))
                            now.push_back(v);
                if (!open)
                    now.push_back(id);
                PrefStore::get().set("general", kCollapsedGroupsPref, now);
            });
        }
        groupsLayout->addStretch(1);
        examplesArea->setWidget(groups);
        examplesArea->setFixedWidth(examplesWidth(1));
        right->addWidget(examplesArea, 1);

        showNews(news::cached());
        QPointer<StartupDialog> self = this;
        news::refresh([self](const std::vector<news::Item>& items) {
            if (self)
                self->showNews(items);
        });
        layout->addSpacing(12);
        auto* bottom = new QHBoxLayout;
        bottom->setSpacing(16);
        bottom->addWidget(show);
        bottom->addStretch(1);
        if (QLabel* thanks = makeMadePossibleBy(this))
            bottom->addWidget(thanks);
        layout->addLayout(bottom);
    }
    else
    {
        auto* title = new QLabel("Recent Scenes", this);
        title->setObjectName("startupTitle");
        layout->addWidget(title);
        layout->addWidget(mList, 1);
        auto* row = new QHBoxLayout();
        row->addWidget(show);
        row->addStretch(1);
        row->addWidget(newScene);
        row->addWidget(browse);
        layout->addLayout(row);
    }

    mList->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(mList, &QTreeWidget::customContextMenuRequested, this, [this](const QPoint& at) { showRecentMenu(at); });

    // Queued: opening a scene tears this dialog down, and Qt's mouse handler still uses the list after emitting.
    connect(mList, &QTreeWidget::itemActivated, this, [this] { openSelected(mList); }, Qt::QueuedConnection);
    for (QListWidget* examples : mExampleLists)
    {
        connect(examples, &QListWidget::itemActivated, this, [this] { openExampleSelected(); }, Qt::QueuedConnection);
        examples->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(examples, &QListWidget::customContextMenuRequested, this, [this, examples](const QPoint& at) { showExampleMenu(examples, at); });
        // One selection across the two lists, so Enter opens what is highlighted.
        connect(examples, &QListWidget::itemPressed, mList, [this, examples] {
            mList->setCurrentItem(nullptr);
            for (QListWidget* other : mExampleLists)
                if (other != examples)
                    other->setCurrentItem(nullptr);
        });
        connect(mList, &QTreeWidget::itemPressed, examples, [examples] { examples->setCurrentItem(nullptr); });
    }
    connect(newScene, &QPushButton::clicked, this, [this] {
        auto create = mHooks.newScene;
        reject();
        if (create)
            create();
    });
    connect(browse, &QPushButton::clicked, this, [this] {
        auto open = mHooks.open;
        reject();
        if (open)
            open({});
    });
    resize(welcome ? QSize(20 + kRecentWidth + 24 + kMiddleWidth + 24 + examplesWidth(1) + 20, 900) : QSize(560, 420));
    qApp->installEventFilter(this);
}

void StartupDialog::showNews(const std::vector<news::Item>& items)
{
    // What was seen before this dialog opened: items stay marked New for the whole showing.
    if (!mSeenLoaded)
    {
        mSeenBefore = news::seenIds();
        mSeenLoaded = true;
    }
    const std::string today = QDate::currentDate().toString(Qt::ISODate).toStdString();
    mNewsItems.clear();
    std::vector<news::Item> showcase;
    for (const news::Item& item : items)
        if (!news::isShowcase(item))
            mNewsItems.push_back(item);
        else if (news::running(item, today))
            showcase.push_back(item);
    mNewsShown = news::firstUnseen(mNewsItems, mSeenBefore) / kNewsPage * kNewsPage;

    // The showcase entry stays put for the whole showing; the next one comes up next time.
    auto shown = std::ranges::find(showcase, mShowcaseId, &news::Item::id);
    if (shown == showcase.end())
    {
        const int pick = news::pickShowcase(showcase, PrefStore::get().value("general", news::kShowcaseViewsPref, json::object()));
        if (pick >= 0)
        {
            shown = showcase.begin() + pick;
            mShowcaseId = shown->id;
            news::countView(mShowcaseId);
        }
    }
    delete mShowcaseCard;
    if (shown != showcase.end())
        mShowcaseCard = new ShowcaseCard(*shown, QPixmap(news::imageFile(*shown)), kShowcaseSize, mNews);
    else
        mShowcaseCard = makeShowcasePlaceholder();
    mNewsBand->addWidget(mShowcaseCard);
    showNewsItem();
}

QWidget* StartupDialog::makeShowcasePlaceholder()
{
    news::Item placeholder;
    placeholder.title = "Community art";
    placeholder.body = "Placeholder";
    QPixmap art;
    for (const io::examples::Example& x : mExampleList)
        if (x.name == "Trim Frieze" && !x.thumbnail.empty())
            art = QPixmap(qpath(x.thumbnail));
    return new ShowcaseCard(placeholder, art, kShowcaseSize, mNews);
}

void StartupDialog::showNewsItem()
{
    delete mNewsCard;
    delete mNewsCard2;
    if (mNewsItems.empty())
        return;
    const int pages = int((mNewsItems.size() + kNewsPage - 1) / kNewsPage);
    // Queued: the step comes from a button on the card being replaced.
    auto step = [this, pages](int by) {
        QTimer::singleShot(0, this, [this, by, pages] {
            mNewsShown = size_t(std::clamp(int(mNewsShown / kNewsPage) + by, 0, pages - 1)) * kNewsPage;
            showNewsItem();
        });
    };
    auto card = [&](size_t index, int page, int count) {
        const news::Item& item = mNewsItems[index];
        const bool fresh = std::ranges::find(mSeenBefore, item.id) == mSeenBefore.end();
        news::markSeen(item.id);
        return new NewsCard(item, fresh, page, count, step, mNews);
    };
    mNewsCard = card(mNewsShown, int(mNewsShown / kNewsPage), pages);
    mNewsBand->insertWidget(0, mNewsCard);
    if (mNewsShown + 1 < mNewsItems.size())
    {
        mNewsCard2 = card(mNewsShown + 1, 0, 1);
        mNewsBand->insertWidget(1, mNewsCard2);
    }
    fitNews();
}

void StartupDialog::fitNews()
{
    if (!mNewsCard2 || !mMiddle)
        return;
    const int card = mNewsCard2->height() + mMiddle->spacing();
    const int content = mMiddle->sizeHint().height() + (mNewsCard2->isHidden() ? card : 0);
    mNewsCard2->setHidden(content > mMiddle->geometry().height());
}

void StartupDialog::resizeEvent(QResizeEvent* e)
{
    QDialog::resizeEvent(e);
    fitNews();
}

int StartupDialog::examplesWidth(int across) const
{
    constexpr int spacing = 6;
    return across * (ExampleCard::kSize.width() + 12) + 2 * spacing + 2 + style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, this);
}

QListWidgetItem* StartupDialog::currentExample() const
{
    for (QListWidget* list : mExampleLists)
        if (QListWidgetItem* item = list->currentItem(); item && item->isSelected())
            return item;
    return nullptr;
}

void StartupDialog::present()
{
    QWidget* anchor = parentWidget();
    QScreen* screen = anchor ? anchor->screen() : QGuiApplication::primaryScreen();
    QRect area = screen ? screen->availableGeometry() : QRect(0, 0, 1600, 900);
    // Never bigger than the screen: the page scrolls instead.
    resize(size().boundedTo(area.size() * 0.92));
    move(area.center() - QPoint(width() / 2, height() / 2));
    show();
    if (mWelcome)
    {
        roundWindow(this, themeColor("hover"));
        // Draws the eye on opening: round Essentials, then round the support card beside it.
        if (auto* essentials = findChild<QFrame*>("essentialsCard"))
            new BorderSweep(essentials, {.delayMs = 350, .durationMs = 1100, .radius = kCardRadius});
        if (auto* support = findChild<QFrame*>("supportCard"))
            new BorderSweep(support, {.delayMs = 1200, .durationMs = 1100, .radius = kCardRadius});
    }
    raise();
    activateWindow();
    mList->setFocus();
    mReclaimFocus.start();
}

bool StartupDialog::eventFilter(QObject* obj, QEvent* e)
{
    // With activate-on-singleclick Qt opens the item on any button's release; the context menu event still arrives.
    if (e->type() == QEvent::MouseButtonPress || e->type() == QEvent::MouseButtonRelease || e->type() == QEvent::MouseButtonDblClick)
        if (static_cast<QMouseEvent*>(e)->button() != Qt::LeftButton &&
            (obj == mList->viewport() || std::ranges::any_of(mExampleLists, [obj](QListWidget* l) { return obj == l->viewport(); })))
            return true;
    const bool key = e->type() == QEvent::KeyPress && isVisible() && obj->isWidgetType();
    const bool mine = key && static_cast<QWidget*>(obj)->window() == this;
    // Esc dismisses from any window, since the main window often holds the keyboard; a menu or modal dialog keeps its own.
    if (key && (mine || (!QApplication::activePopupWidget() && !QApplication::activeModalWidget())))
        if (auto* ke = static_cast<QKeyEvent*>(e); ke->key() == Qt::Key_Escape && ke->modifiers() == Qt::NoModifier)
        {
            reject();
            return true;
        }
    if (mine)
    {
        auto* ke = static_cast<QKeyEvent*>(e);
        // The main window's shortcuts don't reach a tool window, and these two replace what the dialog is for.
        if (ke->matches(QKeySequence::Open) || ke->matches(QKeySequence::New))
        {
            auto run = ke->matches(QKeySequence::Open) ? std::function<void()>([open = mHooks.open] {
                if (open)
                    open({});
            })
                                                       : mHooks.newScene;
            reject();
            if (run)
                run();
            return true;
        }
        // Space opens the highlighted scene or example like Enter, instead of toggling the list selection.
        const bool example = std::ranges::find(mExampleLists, obj) != mExampleLists.end();
        if (ke->key() == Qt::Key_Space && ke->modifiers() == Qt::NoModifier && (obj == mList || example))
        {
            if (example ? currentExample() != nullptr : mList->currentItem() != nullptr)
                QTimer::singleShot(0, this, [this, example] { example ? openExampleSelected() : openSelected(mList); });
            return true;
        }
    }
    // The main window finishes activating after the dialog is shown at startup and would take the keyboard. Only then:
    // later activations are the user going back to the window.
    if (e->type() == QEvent::WindowActivate && obj == parentWidget() && isVisible() && mReclaimFocus.isValid() &&
        mReclaimFocus.elapsed() < 2000)
        QTimer::singleShot(0, this, [this] {
            activateWindow();
            mList->setFocus();
        });
    if (e->type() == QEvent::MouseButtonPress && isVisible() && !mWelcome)
    {
        auto* me = static_cast<QMouseEvent*>(e);
        auto* w = qobject_cast<QWidget*>(obj);
        if (w && w->window() != this && !qobject_cast<QMenu*>(w->window()) && !geometry().contains(me->globalPosition().toPoint()))
            reject();
    }
    return QDialog::eventFilter(obj, e);
}

void StartupDialog::openExampleSelected()
{
    QListWidgetItem* item = currentExample();
    if (!item)
        return;
    if (item->data(kSampleRole).toBool())
    {
        openSampleSelected();
        return;
    }
    io::examples::Example x = mExampleList[size_t(item->data(kKindRole).toInt())];
    auto open = mHooks.openExample;
    accept();
    if (open)
        open(x);
}

void StartupDialog::openSampleSelected()
{
    QListWidgetItem* item = currentExample();
    if (!item)
        return;
    const io::samples::Sample s = mSampleList[size_t(item->data(kKindRole).toInt())];
    // The details and the download sit over the welcome screen, which stays until the scene is ready to open.
    QPointer<StartupDialog> self = this;
    sampleScenes::fetch(this, s, mHooks.mayReplaceScene, [self, s] {
        auto open = self ? self->mHooks.openSample : nullptr;
        if (self)
            self->accept();
        if (open)
            open(s);
    });
    if (self)
        for (QListWidget* list : mExampleLists)
            list->clearSelection();
}

namespace
{
/** A context menu shown with popup(), never exec(): a queued scene open can delete the dialog while the menu is up. */
QMenu* popupMenu(QWidget* parent)
{
    auto* menu = new QMenu(parent);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    return menu;
}
} // namespace

void StartupDialog::showRecentMenu(const QPoint& at)
{
    QTreeWidgetItem* item = mList->itemAt(at);
    if (!item || item->data(0, kPathRole).toString().isEmpty())
        return;
    const QString path = item->data(0, kPathRole).toString();
    QMenu* menu = popupMenu(this);
    menu->addAction(icon("folder-search"), "Open Containing Folder", [path] { fileOps::reveal(path); });
    menu->addAction(icon("x"), "Remove from Recents", [this, item] { removeRecent(item); });
    menu->popup(mList->viewport()->mapToGlobal(at));
}

void StartupDialog::showExampleMenu(QListWidget* list, const QPoint& at)
{
    QListWidgetItem* item = list->itemAt(at);
    if (!item || !item->data(kSampleRole).toBool())
        return;
    const size_t index = size_t(item->data(kKindRole).toInt());
    const io::samples::Sample& s = mSampleList[index];
    const fs::path dir = io::samples::installDir(s);
    std::error_code ec;
    if (io::samples::bundled(s) || !fs::exists(dir, ec))
        return;

    QStringList sharing;
    for (const io::samples::Sample& other : mSampleList)
        if (other.archive == s.archive && other.id != s.id)
            sharing << QString::fromStdString(other.name);
    const QString what = sharing.isEmpty() ? QString("Move Download to Trash") : "Move Download to Trash (with " + sharing.join(", ") + ")";

    QMenu* menu = popupMenu(this);
    menu->addAction(icon("folder-search"), "Open Containing Folder", [dir] { fileOps::reveal(qpath(dir)); });
    menu->addAction(icon("trash"), what, [this, index] { trashSample(index); });
    menu->popup(list->viewport()->mapToGlobal(at));
}

void StartupDialog::trashSample(size_t index)
{
    const io::samples::Sample s = mSampleList[index];
    const QString dir = qpath(io::samples::installDir(s));
    if (!QFile::moveToTrash(dir))
    {
        QMessageBox::warning(this, "Move to Trash", "Couldn't move " + dir + " to the trash. A scene from it may still be open.");
        return;
    }
    for (QListWidget* list : mExampleLists)
        for (int row = 0; row < list->count(); ++row)
        {
            QListWidgetItem* item = list->item(row);
            if (!item->data(kSampleRole).toBool())
                continue;
            const io::samples::Sample& x = mSampleList[size_t(item->data(kKindRole).toInt())];
            if (x.archive == s.archive)
                item->setData(kBadgeRole, "Download  " + QString::fromStdString(io::samples::formatSize(x.size)));
        }
}

void StartupDialog::removeRecent(QTreeWidgetItem* item)
{
    const std::string path = fs::path(item->data(0, kPathRole).toString().toStdWString()).generic_string();
    json recent = PrefStore::get().value("general", "/recentFiles", json::array());
    if (recent.is_array())
    {
        recent.erase(std::remove(recent.begin(), recent.end(), json(path)), recent.end());
        PrefStore::get().set("general", "/recentFiles", recent);
    }
    delete item;
}

void StartupDialog::openSelected(QTreeWidget* list)
{
    QTreeWidgetItem* item = list->currentItem();
    if (!item || item->data(0, kPathRole).toString().isEmpty())
        return;
    fs::path p = item->data(0, kPathRole).toString().toStdWString();
    if (list->indexOfTopLevelItem(item) == 0)
        achievementRules::lastSceneReopened();
    auto open = mHooks.open;
    accept();
    if (open)
        open(p);
}

namespace
{
/** Held while the dialog replaces the scene itself, so it ignores the state changes that causes. */
struct BusyScope
{
    explicit BusyScope(bool& b) : busy(b) { busy = true; }
    ~BusyScope() { busy = false; }
    bool& busy;
};

constexpr const char* kCurrentKey = "current";

QString versionKey(const fs::path& file)
{
    return QString::fromStdWString(file.generic_wstring());
}
} // namespace

VersionsDialog::VersionsDialog(const fs::path& scene, Hooks hooks, QWidget* parent)
    : QDialog(parent), mScene(scene), mHooks(std::move(hooks))
{
    const QString name = QString::fromStdString(history::stemFor(scene)) + (scene.empty() ? QString() : qpath(scene.extension()));
    setWindowTitle("Versions of " + name);
    setAttribute(Qt::WA_DeleteOnClose);
    auto* layout = new QVBoxLayout(this);
    mList = makeList(this, {"Kind", "Date", "Size", "State", "Details"});
    mList->setSortingEnabled(false);
    layout->addWidget(mList, 1);

    auto* row = new QHBoxLayout();
    auto* note = new QLabel("Open shows a version and leaves this list up. Restore puts the selected version in place of " + name +
                                ", but nothing is written until you save.",
                            this);
    note->setWordWrap(true);
    row->addWidget(note, 1);
    mBack = new QPushButton("Go Back", this);
    mBack->setToolTip("Go Back\nReturn to what was open before this list, with its unsaved changes");
    mOpen = new QPushButton("Open", this);
    mRestore = new QPushButton("Restore", this);
    auto* close = new QPushButton("Close", this);
    for (QPushButton* b : {mBack, mOpen, mRestore, close})
    {
        // Enter in the list opens the row; a default button would run it a second time.
        b->setAutoDefault(false);
        row->addWidget(b);
    }
    layout->addLayout(row);

    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    connect(mBack, &QPushButton::clicked, this, [this] { act(mHome, false); });
    connect(mOpen, &QPushButton::clicked, this, [this] { act(selectedKey(), false); });
    connect(mRestore, &QPushButton::clicked, this, [this] { act(selectedKey(), true); });
    connect(mList, &QTreeWidget::itemActivated, this, [this] { act(selectedKey(), false); }, Qt::QueuedConnection);
    connect(mList, &QTreeWidget::currentItemChanged, this, [this] { refreshButtons(); });

    mOpenKey = needsKeeping() ? QString(kCurrentKey) : versionKey(io::currentPath().empty() ? io::versionSource().file : mScene);
    mHome = mOpenKey;

    // Queued, because a load changes the path and the version in separate steps.
    auto later = [self = QPointer<VersionsDialog>(this)](void (VersionsDialog::*fn)()) {
        if (self)
            QMetaObject::invokeMethod(self.data(), [self, fn] { (self.data()->*fn)(); }, Qt::QueuedConnection);
    };
    mSubscriptions = {events::subscribe(events::Event::SceneStateChanged, [later](const events::EventData&) { later(&VersionsDialog::closeIfOtherScene); }),
                      events::subscribe(events::Event::SceneSaved, [later](const events::EventData&) { later(&VersionsDialog::sceneSaved); })};

    populate();
    fetchRevisions();
    resize(820, 420);
}

VersionsDialog::~VersionsDialog()
{
    for (uint64_t id : mSubscriptions)
        events::unsubscribe(id);
}

bool VersionsDialog::needsKeeping() const
{
    // Home put back by Go Back already has its file.
    if (mHomeUnsavedInPlace && mOpenKey == mHome)
        return io::editedSinceOpened();
    return io::edited() || (io::currentPath().empty() && io::versionSource().file.empty());
}

QString VersionsDialog::selectedKey() const
{
    QTreeWidgetItem* item = mList->currentItem();
    return item ? item->data(0, kPathRole).toString() : QString();
}

void VersionsDialog::closeIfOtherScene()
{
    const io::VersionSource& version = io::versionSource();
    const bool ours = version.file.empty() ? io::currentPath() == mScene : version.scene == mScene;
    if (!mBusy && !ours)
        close();
}

void VersionsDialog::sceneSaved()
{
    if (mBusy || mScene.empty() || io::currentPath() != mScene)
        return;
    mOpenKey = mHome = versionKey(mScene);
    populate();
}

void VersionsDialog::refreshButtons()
{
    const QString key = selectedKey();
    const bool loadable = !mBusy && !key.isEmpty() && key != kCurrentKey;
    mOpen->setEnabled(loadable);
    mRestore->setEnabled(loadable);
    mBack->setEnabled(!mBusy && mOpenKey != mHome);
}

void VersionsDialog::populate()
{
    const QString selected = selectedKey();
    const QSignalBlocker block(mList);
    mList->clear();
    auto add = [&](const QString& key, const QString& kind, int64_t time, const QString& size, const QString& details) {
        auto* item = new QTreeWidgetItem(mList);
        item->setText(0, kind);
        item->setText(1, when(time));
        item->setText(2, size);
        item->setText(4, details);
        item->setData(0, kPathRole, key);
        return item;
    };
    auto sized = [](uintmax_t n) { return QLocale().formattedDataSize(qint64(n)); };
    if (mOpenKey == kCurrentKey)
        add(kCurrentKey, "Current", 0, {}, "Unsaved changes");
    std::error_code ec;
    if (!mScene.empty() && fs::is_regular_file(mScene, ec))
        add(versionKey(mScene), "Saved", history::unixTime(mScene), sized(fs::file_size(mScene, ec)), qpath(mScene.filename()))
            ->setToolTip(4, qpath(mScene));
    for (const history::Version& v : history::list(mScene))
        add(versionKey(v.path), historyKindLabel(v.kind), v.time, sized(v.size), qpath(v.path.filename()))->setToolTip(4, qpath(v.path));
    for (const json& r : mRevisions)
    {
        std::string rev = r.value("revision", "");
        std::string change = r.value("change", "");
        std::string desc = r.value("description", "");
        if (size_t nl = desc.find('\n'); nl != std::string::npos)
            desc.resize(nl);
        auto* item = add("revision:" + QString::fromStdString(rev), historyKindLabel(history::Kind::Revision), r.value("time", int64_t(0)), {},
                         QString::fromStdString((change.empty() ? "#" + rev : change) + "  " + r.value("user", "") + ": " + desc));
        item->setData(0, kRevisionRole, QString::fromStdString(rev));
    }
    if (QTreeWidgetItem* item = rowFor(selected.isEmpty() ? mOpenKey : selected))
        mList->setCurrentItem(item);
    else if (mList->topLevelItemCount())
        mList->setCurrentItem(mList->topLevelItem(0));
    markRows();
    for (int col = 0; col < 4; ++col)
        mList->resizeColumnToContents(col);
}

QTreeWidgetItem* VersionsDialog::rowFor(const QString& key) const
{
    for (int i = 0; i < mList->topLevelItemCount(); ++i)
        if (mList->topLevelItem(i)->data(0, kPathRole).toString() == key)
            return mList->topLevelItem(i);
    return nullptr;
}

void VersionsDialog::markRows()
{
    for (int i = 0; i < mList->topLevelItemCount(); ++i)
    {
        QTreeWidgetItem* item = mList->topLevelItem(i);
        const QString key = item->data(0, kPathRole).toString();
        const bool open = key == mOpenKey, viewed = mViewed.contains(key);
        item->setText(3, open ? "Open now" : viewed ? "Viewed" : "");
        for (int col = 0; col < mList->columnCount(); ++col)
        {
            QFont f = mList->font();
            f.setBold(open);
            item->setFont(col, f);
            item->setData(col, Qt::ForegroundRole, viewed && !open ? QVariant(themeColor("dimText")) : QVariant());
        }
    }
    refreshButtons();
}

void VersionsDialog::fetchRevisions()
{
    if (mScene.empty())
        return;
    QPointer<VersionsDialog> self = this;
    fs::path scene = mScene;
    vcs::SourceControl::get().async(
        [scene]() -> json {
            auto provider = vcs::SourceControl::get().providerFor(scene.parent_path());
            json out = json::array();
            if (!provider)
                return out;
            for (const vcs::Revision& r : provider->history(scene, 50))
                out.push_back(r.toJson());
            return out;
        },
        [self](const vcs::AsyncResult& r) {
            if (!self)
                return;
            if (!r.ok)
            {
                log::warn("versions: {}", r.error);
                return;
            }
            self->mRevisions = r.value;
            self->populate();
        });
}

void VersionsDialog::act(const QString& key, bool restore)
{
    QTreeWidgetItem* item = rowFor(key);
    if (mBusy || !item || key == kCurrentKey)
        return;
    const QString label = item->text(0).toLower() + " " + item->text(1).simplified();
    // Restoring what is open keeps the edits made to it since.
    if (restore && key == mOpenKey)
    {
        if (!io::versionSource().file.empty())
        {
            const BusyScope busy(mBusy);
            io::setCurrentPath(mScene);
            io::markModified();
        }
        restored(label);
        return;
    }

    const QString rev = item->data(0, kRevisionRole).toString();
    if (rev.isEmpty())
    {
        load(fs::path(key.toStdWString()), key, restore, label);
        return;
    }
    // Source control revisions are fetched to a cache next to the autosaves first.
    fs::path scene = mScene;
    fs::path dest = history::baseDir("versions") / (scene.stem().string() + "." + rev.left(12).toStdString() + scene.extension().string());
    mBusy = true;
    refreshButtons();
    QPointer<VersionsDialog> self = this;
    vcs::SourceControl::get().async(
        [scene, rev = rev.toStdString(), dest]() -> json {
            auto provider = vcs::SourceControl::get().providerFor(scene.parent_path());
            if (!provider)
                throw vcs::VcsError("the scene is no longer under source control");
            provider->fetchRevision(scene, rev, dest);
            return dest.string();
        },
        [self, key, restore, label, dest](const vcs::AsyncResult& r) {
            if (!self)
                return;
            self->mBusy = false;
            self->refreshButtons();
            // Another scene can open while the revision downloads.
            self->closeIfOtherScene();
            if (!self->isVisible())
                return;
            if (!r.ok)
            {
                QMessageBox::warning(self, "Versions", QString::fromStdString(r.error));
                return;
            }
            self->load(dest, key, restore, label);
        });
}

void VersionsDialog::keepWork()
{
    if (!needsKeeping())
        return;
    const bool inPlace = io::versionSource().file.empty();
    const QString key = versionKey(io::keepUnsaved(mScene));
    if (mOpenKey != mHome)
        return;
    mHome = key;
    mHomeUnsavedInPlace = inPlace;
}

void VersionsDialog::load(const fs::path& file, const QString& key, bool restore, const QString& label)
{
    QString error;
    {
        const BusyScope busy(mBusy);
        refreshButtons();
        try
        {
            keepWork();
            const bool saved = !mScene.empty() && key == versionKey(mScene);
            const bool home = mHomeUnsavedInPlace && key == mHome;
            const bool inPlace = restore || saved || home;
            const json views = io::uiSection("viewports");
            const std::string title = history::stemFor(mScene) + (mScene.empty() ? "" : mScene.extension().string()) + " (" + label.toStdString() + ")";
            const QString before = std::exchange(mOpenKey, QString());
            try
            {
                io::loadVersion(file, mScene, inPlace, title);
            }
            catch (const progress::Cancelled&)
            {
                mOpenKey = before;
                throw;
            }
            mOpenKey = key;
            mViewed.insert(key);
            // The same view in every version, so they can be compared.
            io::loadUiSection("viewports", views);
            if (mHooks.opened)
                mHooks.opened();
            io::acceptUi("viewports");
            // A version only looked at is already on disk, so there is nothing to ask about or autosave.
            if (saved || !inPlace)
                io::markClean();
            else if (home && !restore)
                io::markOpenedUnsaved();
            if (!inPlace)
                io::setVersionSource({mScene, file});
            if (restore)
            {
                restored(label);
                return;
            }
        }
        catch (const progress::Cancelled&)
        {
            log::info("opening the {} was cancelled", label.toStdString());
        }
        catch (const std::exception& e)
        {
            error = QString::fromStdString(e.what());
        }
    }
    populate();
    raise();
    activateWindow();
    mList->setFocus();
    if (!error.isEmpty())
        QMessageBox::warning(this, "Versions", error);
}

void VersionsDialog::restored(const QString& label)
{
    if (mHooks.restored)
        mHooks.restored(label);
    accept();
}
} // namespace lila::ui
