#include "ui/BringBack.h"

#include "core/Events.h"
#include "core/Progress.h"
#include "io/UndoRecord.h"
#include "ops/Command.h"
#include "ui/Controls.h"
#include "ui/UiCommon.h"
#include "ui/UndoHistory.h"
#include "ui/ViewportToast.h"

#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QStackedLayout>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <vector>

namespace lila::ui::bringBack
{
namespace
{
namespace ur = io::undoRecord;

QString when(int64_t seconds)
{
    const QDateTime t = QDateTime::fromSecsSinceEpoch(seconds);
    return t.date() == QDate::currentDate() ? t.toString("HH:mm") : t.toString("d MMM HH:mm");
}

class Dialog : public QDialog
{
public:
    explicit Dialog(QWidget* parent) : QDialog(parent)
    {
        setWindowTitle("Bring Back from History");
        setObjectName("bringBack");
        setAttribute(Qt::WA_DeleteOnClose);
        resize(440, 420);
        auto* v = new QVBoxLayout(this);
        v->setSpacing(8);

        mFilter = new controls::Segmented(this);
        mFilter->add("Missing", {}, "Objects the recording has that the scene doesn't", 0);
        mFilter->add("All Objects", {}, "Objects in the scene too, to copy an earlier version of one", 1);
        mFilter->setCurrent(0);
        v->addWidget(mFilter);

        auto* area = new QWidget(this);
        mStack = new QStackedLayout(area);
        mStack->setContentsMargins(0, 0, 0, 0);
        mList = new QTreeWidget(area);
        mList->setHeaderLabels({"Object", "Last Changed"});
        mList->setRootIsDecorated(false);
        mList->setUniformRowHeights(true);
        mList->header()->setStretchLastSection(false);
        mList->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        mList->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        mEmpty = new QLabel(area);
        mEmpty->setAlignment(Qt::AlignCenter);
        mEmpty->setWordWrap(true);
        controls::setRole(mEmpty, "dim");
        mStack->addWidget(mList);
        mStack->addWidget(mEmpty);
        v->addWidget(area, 1);

        auto* form = new QFormLayout;
        mStep = new QComboBox(this);
        mStep->setObjectName("bringBackStep");
        mStep->setToolTip("The step to copy the object from");
        form->addRow("As of Step", mStep);
        v->addLayout(form);

        auto* buttons = new QHBoxLayout;
        buttons->addStretch(1);
        auto* close = new QPushButton("Close", this);
        close->setAutoDefault(false);
        mGo = new QPushButton("Bring Back", this);
        mGo->setDefault(true);
        buttons->addWidget(close);
        buttons->addWidget(mGo);
        v->addLayout(buttons);

        connect(close, &QPushButton::clicked, this, &QDialog::close);
        connect(mGo, &QPushButton::clicked, this, [this] { bringBack(); });
        connect(mList, &QTreeWidget::itemDoubleClicked, this, [this] { bringBack(); });
        connect(mList, &QTreeWidget::currentItemChanged, this, [this] { fillSteps(); });
        connect(mFilter, &controls::Segmented::picked, this, [this] { fill(); });
        for (events::Event e : {events::Event::SceneNew, events::Event::SceneOpened})
            mEvents.push_back(events::subscribe(e, [this](const events::EventData&) { this->close(); }));
        fill();
    }

    ~Dialog() override
    {
        for (events::SubscriptionId id : mEvents)
            events::unsubscribe(id);
    }

private:
    void fill()
    {
        try
        {
            mObjects = ur::recordedObjects(mFilter->current() == 1);
        }
        catch (const progress::Cancelled&)
        {
            mObjects.clear();
        }
        mList->clear();
        for (size_t i = 0; i < mObjects.size(); ++i)
        {
            const ur::RecordedObject& o = mObjects[i];
            const ur::ObjectVersion& last = o.versions.back();
            auto* item = new QTreeWidgetItem(mList, {QString::fromStdString(o.path).mid(1).replace('|', " > "), undoStepLabel(last.label) + ", " + when(last.time)});
            item->setData(0, Qt::UserRole, qulonglong(i));
            item->setToolTip(0, niceName(o.type));
        }
        mEmpty->setText(mFilter->current() == 1 ? "No objects recorded yet." : "Nothing is missing. Objects you delete or undo while recording are listed here.");
        mStack->setCurrentIndex(mObjects.empty() ? 1 : 0);
        if (!mObjects.empty())
            mList->setCurrentItem(mList->topLevelItem(0));
        fillSteps();
    }

    const ur::RecordedObject* current() const
    {
        const QTreeWidgetItem* item = mList->currentItem();
        const size_t i = item ? size_t(item->data(0, Qt::UserRole).toULongLong()) : mObjects.size();
        return i < mObjects.size() ? &mObjects[i] : nullptr;
    }

    void fillSteps()
    {
        mStep->clear();
        if (const ur::RecordedObject* o = current())
            for (size_t i = o->versions.size(); i-- > 0;)
                mStep->addItem(undoStepLabel(o->versions[i].label) + ", " + when(o->versions[i].time), qulonglong(o->versions[i].entry));
        mStep->setEnabled(mStep->count() > 1);
        mGo->setEnabled(mStep->count() > 0);
    }

    void bringBack()
    {
        const ur::RecordedObject* o = current();
        if (!o || mStep->currentIndex() < 0)
            return;
        try
        {
            const std::string made =
                ops::execute("undoHistoryBringBack", {{"args", {o->path}}, {"entry", mStep->currentData().toULongLong()}}, CallSource::UI).get<std::string>();
            viewportToast::showActive("Brought back " + QString::fromStdString(made), 2500);
            fill();
        }
        catch (const CommandError& e)
        {
            viewportToast::showActive(QString::fromUtf8(e.what()), 8000, viewportToast::Kind::Error);
        }
    }

    std::vector<ur::RecordedObject> mObjects;
    std::vector<events::SubscriptionId> mEvents;
    controls::Segmented* mFilter = nullptr;
    QStackedLayout* mStack = nullptr;
    QTreeWidget* mList = nullptr;
    QLabel* mEmpty = nullptr;
    QComboBox* mStep = nullptr;
    QPushButton* mGo = nullptr;
};
} // namespace

void open()
{
    static QPointer<Dialog> dialog;
    if (!dialog)
        dialog = new Dialog(QApplication::activeWindow());
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}
} // namespace lila::ui::bringBack
