#include "ui/ReleaseNotes.h"

#include "core/Version.h"
#include "ui/DocsUi.h"
#include "ui/IssueReport.h"
#include "ui/Theme.h"
#include "ui/WelcomeNews.h"

#include <QApplication>
#include <QDate>
#include <QDialog>
#include <QFile>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QMainWindow>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <limits>
#include <memory>

namespace lila::ui
{
namespace
{
constexpr int kTagWidth = 64;
constexpr int kMarkWidth = 20;
constexpr int kPageTop = 20;

/** The timeline beside a run of same-kind changes: a dot on the change's first line, joined to the rest of the run. */
class TimelineMark : public QWidget
{
public:
    TimelineMark(bool fix, bool first, bool last, int dotY, QWidget* parent)
        : QWidget(parent), mFix(fix), mFirst(first), mLast(last), mDotY(dotY)
    {
        setFixedWidth(kMarkWidth);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const qreal x = width() / 2.0;
        p.setPen(QPen(themeColor("border"), 1.0));
        if (!mFirst)
            p.drawLine(QPointF(x, 0), QPointF(x, mDotY));
        if (!mLast)
            p.drawLine(QPointF(x, mDotY), QPointF(x, height()));
        // Covers the line inside a fix's ring.
        p.setPen(Qt::NoPen);
        p.setBrush(themeColor("window"));
        p.drawEllipse(QPointF(x, mDotY), 3.0, 3.0);
        paintChangeMark(p, QPointF(x, mDotY), mFix);
    }

private:
    bool mFix;
    bool mFirst;
    bool mLast;
    int mDotY;
};

QString shortDate(const std::string& iso)
{
    const QDate d = QDate::fromString(QString::fromStdString(iso), Qt::ISODate);
    return d.isValid() ? QLocale().toString(d, "MMM d, yyyy") : QString::fromStdString(iso);
}

QWidget* releaseSection(const news::Release& release, QWidget* parent)
{
    auto* section = new QWidget(parent);
    auto* column = new QVBoxLayout(section);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(14);

    auto* head = new QHBoxLayout;
    head->setSpacing(12);
    auto* version = new QLabel("Version " + QString::fromStdString(release.version), section);
    version->setObjectName("rnVersion");
    head->addWidget(version, 0, Qt::AlignBaseline);
    auto* date = new QLabel(shortDate(release.date), section);
    date->setObjectName("rnDate");
    head->addWidget(date, 0, Qt::AlignBaseline);
    if (release.version == version::number())
    {
        auto* installed = new QLabel("Installed", section);
        installed->setObjectName("rnInstalled");
        head->addWidget(installed, 0, Qt::AlignVCenter);
    }
    head->addStretch();
    column->addLayout(head);

    if (release.changes.empty())
    {
        auto* none = new QLabel("No notes for this release.", section);
        none->setObjectName("rnNone");
        column->addWidget(none);
        return section;
    }

    std::vector<std::string> updates, fixes;
    for (const news::Change& change : release.changes)
        (change.fix ? fixes : updates).push_back(change.text);

    auto* grid = new QGridLayout;
    grid->setHorizontalSpacing(10);
    grid->setVerticalSpacing(0);
    grid->setColumnMinimumWidth(0, kTagWidth);
    grid->setColumnStretch(2, 1);
    const int dotY = section->fontMetrics().height() / 2 + 1;
    int row = 0;
    auto addRun = [&](const std::vector<std::string>& run, bool fix) {
        for (size_t i = 0; i < run.size(); ++i)
        {
            const bool first = i == 0, last = i + 1 == run.size();
            if (first)
            {
                auto* tag = new QLabel(fix ? "Bug fix" : "Update", section);
                tag->setObjectName(fix ? "rnFix" : "rnUpdate");
                grid->addWidget(tag, row, 0, Qt::AlignLeft | Qt::AlignTop);
            }
            grid->addWidget(new TimelineMark(fix, first, last, dotY, section), row, 1);
            auto* text = new QLabel(QString::fromStdString(run[i]), section);
            text->setObjectName("rnChange");
            text->setWordWrap(true);
            text->setTextInteractionFlags(Qt::TextSelectableByMouse);
            text->setContentsMargins(0, 0, 0, last ? 0 : 10);
            grid->addWidget(text, row, 2);
            ++row;
        }
    };
    addRun(updates, false);
    if (!updates.empty() && !fixes.empty())
        grid->setRowMinimumHeight(row++, 16);
    addRun(fixes, true);
    column->addLayout(grid);
    return section;
}

QString styleSheet()
{
    QString sheet = R"(
        QDialog#releaseNotes, QScrollArea#rnScroll, QWidget#rnPage { background: $window; }
        QListWidget#rnVersions { background: $chrome; color: $text; border: none; padding: 8px 8px; outline: 0; }
        QListWidget#rnVersions::item { padding: 4px 10px; border: none; border-radius: 4px; }
        QListWidget#rnVersions::item:hover:enabled { background: $hover; }
        QListWidget#rnVersions::item:selected { background: $checked; color: $bright; }
        QLabel#rnVersion { color: $bright; font-size: 13pt; font-weight: 600; }
        QLabel#rnDate { color: $dim; font-size: 11pt; }
        QLabel#rnInstalled { color: $dim; border: 1px solid $border; border-radius: 4px; padding: 0px 6px; font-size: 8pt; font-weight: 600; }
        QLabel#rnChange { color: $text; }
        QLabel#rnNone { color: $dim; }
        QLabel#rnUpdate { background: $updateSoft; color: $update; border-radius: 8px; padding: 1px 8px; font-size: 8pt; font-weight: 600; }
        QLabel#rnFix { background: $fixSoft; color: $fix; border-radius: 8px; padding: 1px 8px; font-size: 8pt; font-weight: 600; }
        QFrame#rnRule { background: $border; border: none; }
        QPushButton#rnLink { color: $dim; border: none; background: transparent; padding: 0px; font-weight: 600; }
        QPushButton#rnLink:hover { color: $bright; }
    )";
    const std::pair<const char*, const char*> vars[] = {
        {"$window", "window"}, {"$chrome", "chrome"}, {"$text", "text"},     {"$hover", "hover"},
        {"$checked", "checked"}, {"$bright", "brightText"}, {"$dim", "dimText"}, {"$border", "border"},
    };
    replaceChangeColors(sheet);
    for (const auto& [name, token] : vars)
        sheet.replace(name, themeColor(token).name());
    return sheet;
}

QMainWindow* notesMainWindow(QWidget* from)
{
    if (auto* w = qobject_cast<QMainWindow*>(from ? from->window() : nullptr))
        return w;
    for (QWidget* w : QApplication::topLevelWidgets())
        if (auto* main = qobject_cast<QMainWindow*>(w))
            return main;
    return nullptr;
}

QPointer<QDialog> gOpen;
} // namespace

void paintChangeMark(QPainter& p, const QPointF& center, bool fix)
{
    const QColor ink = themeColor(fix ? "issueWarning" : "issueInfo");
    p.setPen(fix ? QPen(ink, 1.5) : QPen(Qt::NoPen));
    p.setBrush(fix ? QBrush(Qt::NoBrush) : QBrush(ink));
    p.drawEllipse(center, 3.0, 3.0);
}

void replaceChangeColors(QString& sheet)
{
    auto soft = [](const char* token) {
        const QColor c = themeColor(token);
        return QString("rgba(%1, %2, %3, %4)").arg(c.red()).arg(c.green()).arg(c.blue()).arg(themeColor("window").lightnessF() > 0.5 ? 0.16 : 0.2);
    };
    sheet.replace("$updateSoft", soft("issueInfo")).replace("$fixSoft", soft("issueWarning"));
    sheet.replace("$update", themeColor("issueInfo").name()).replace("$fix", themeColor("issueWarning").name());
}

void showReleaseNotes(QWidget* parent)
{
    if (gOpen)
    {
        gOpen->raise();
        gOpen->activateWindow();
        return;
    }
    std::vector<news::Release> releases;
    if (const std::optional<docs::Root> root = docs::currentRoot())
        if (QFile f(QString::fromStdWString((root->dir / "docs" / "changelog.md").wstring())); f.open(QIODevice::ReadOnly))
            releases = news::latestReleases(f.readAll().toStdString(), std::numeric_limits<size_t>::max());
    if (releases.empty())
        return docs::open("changelog");

    auto* dialog = new QDialog(parent);
    gOpen = dialog;
    dialog->setObjectName("releaseNotes");
    dialog->setWindowTitle("Release Notes");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    // The sheet is built from the current theme's colours, so the grey remapping must not theme it again.
    dialog->setProperty("lilaRawColors", true);
    dialog->setStyleSheet(styleSheet());

    auto* row = new QHBoxLayout(dialog);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(0);
    auto* list = new QListWidget(dialog);
    list->setObjectName("rnVersions");
    list->setFixedWidth(176);
    list->setFrameShape(QFrame::NoFrame);
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    row->addWidget(list);

    auto* scroll = new QScrollArea(dialog);
    scroll->setObjectName("rnScroll");
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* page = new QWidget;
    page->setObjectName("rnPage");
    auto* column = new QVBoxLayout(page);
    column->setContentsMargins(28, kPageTop, 28, 28);
    column->setSpacing(22);

    auto* links = new QHBoxLayout;
    links->setSpacing(16);
    auto addLink = [&](const QString& label, void (*open)(QMainWindow*)) {
        auto* button = new QPushButton(label, page);
        button->setObjectName("rnLink");
        button->setCursor(Qt::PointingHandCursor);
        QObject::connect(button, &QPushButton::clicked, dialog, [dialog, open] {
            if (QMainWindow* main = notesMainWindow(dialog->parentWidget()))
                open(main);
        });
        links->addWidget(button);
    };
    addLink("Report Issue", &issueReport::showBug);
    addLink("Request Feature", &issueReport::showRequest);
    links->addStretch();
    column->addLayout(links);

    std::vector<QWidget*> sections;
    std::vector<int> rowOf;
    QString month;
    for (size_t i = 0; i < releases.size(); ++i)
    {
        if (i > 0)
        {
            auto* rule = new QFrame(page);
            rule->setObjectName("rnRule");
            rule->setFixedHeight(1);
            column->addWidget(rule);
        }
        sections.push_back(releaseSection(releases[i], page));
        column->addWidget(sections.back());

        const QDate d = QDate::fromString(QString::fromStdString(releases[i].date), Qt::ISODate);
        if (const QString m = d.isValid() ? QLocale().toString(d, "MMMM yyyy") : QString(); m != month)
        {
            month = m;
            auto* header = new QListWidgetItem(m, list);
            header->setFlags(Qt::NoItemFlags);
            header->setForeground(themeColor("dimText"));
            QFont font = header->font();
            font.setPointSizeF(font.pointSizeF() * 0.9);
            font.setBold(true);
            header->setFont(font);
            header->setTextAlignment(Qt::AlignLeft | Qt::AlignBottom);
            if (list->count() > 1)
                header->setSizeHint(QSize(0, list->fontMetrics().height() + 22));
        }
        auto* item = new QListWidgetItem(QString::fromStdString(releases[i].version), list);
        item->setData(Qt::UserRole, int(i));
        rowOf.push_back(list->row(item));
    }
    column->addStretch();
    scroll->setWidget(page);
    row->addWidget(scroll, 1);

    // Picking a version scrolls to it; scrolling picks the version at the top. A pick near the end can't bring its
    // section to the top, so the scroll it causes must not pick another version.
    auto picking = std::make_shared<bool>(false);
    QObject::connect(list, &QListWidget::currentRowChanged, dialog, [=](int r) {
        const QListWidgetItem* item = list->item(r);
        if (!item || !item->data(Qt::UserRole).isValid())
            return;
        *picking = true;
        scroll->verticalScrollBar()->setValue(sections[size_t(item->data(Qt::UserRole).toInt())]->y() - kPageTop);
        *picking = false;
    });
    QObject::connect(scroll->verticalScrollBar(), &QScrollBar::valueChanged, dialog, [=](int value) {
        if (*picking)
            return;
        size_t at = 0;
        for (size_t i = 0; i < sections.size(); ++i)
            if (sections[i]->y() - kPageTop <= value + 8)
                at = i;
        const QSignalBlocker block(list);
        list->setCurrentRow(rowOf[at]);
    });
    {
        const QSignalBlocker block(list);
        list->setCurrentRow(rowOf.front());
    }

    QWidget* over = parent ? parent->window() : nullptr;
    const QRect avail = (over ? over->screen() : QApplication::primaryScreen())->availableGeometry();
    dialog->resize(std::min(900, avail.width() - 80), std::min(760, avail.height() - 80));
    const QPoint centre = over ? over->geometry().center() : avail.center();
    dialog->move(centre - QPoint(dialog->width() / 2, dialog->height() / 2));
    dialog->show();
}
} // namespace lila::ui
