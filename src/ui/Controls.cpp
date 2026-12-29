#include "ui/Controls.h"

#include "core/PrefStore.h"
#include "ui/Actions.h"
#include "ui/Icons.h"
#include "ui/OptionBox.h"
#include "ui/PanelDefaults.h"
#include "ui/Theme.h"

#include <QButtonGroup>
#include <QEvent>
#include <QEnterEvent>
#include <QPointer>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScrollArea>
#include <QKeyEvent>
#include <QScrollBar>
#include <QShortcut>
#include <QSpinBox>
#include <QStyle>
#include <QStyleOptionToolButton>
#include <QStylePainter>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <memory>
#include <optional>
#include <cmath>

namespace lila::ui::controls
{
namespace
{
QString labelFor(const std::string& actionId, const QString& label)
{
    if (!label.isEmpty())
        return label;
    const Action* a = actions::find(actionId);
    return a ? QString::fromStdString(actions::displayLabel(actionId)) : QString::fromStdString(actionId);
}

constexpr int kValueFieldMinWidth = 44;
constexpr int kRowHeight = 30;
constexpr int kRowIcon = 18;
constexpr int kRowPad = 10;
constexpr int kRowGap = 10;
constexpr int kRowArrow = 18;

/** One step up from the UI font, so a 9 pt UI gives the 13 px rows and headers the toolkits are drawn at. */
QFont stepUp(QFont f, QFont::Weight weight)
{
    f.setPointSizeF(f.pointSizeF() * 13.0 / 12.0);
    f.setWeight(weight);
    return f;
}

/** Icon and label packed against the left edge; the label column lines up across rows whether or not an icon is set. */
class RowButton : public QToolButton
{
public:
    using QToolButton::QToolButton;

protected:
    void paintEvent(QPaintEvent*) override
    {
        QStylePainter p(this);
        QStyleOptionToolButton opt;
        initStyleOption(&opt);
        QStyleOptionToolButton panel = opt;
        panel.text.clear();
        panel.icon = QIcon();
        p.drawComplexControl(QStyle::CC_ToolButton, panel);

        const QRect iconRect(kRowPad, (height() - kRowIcon) / 2, kRowIcon, kRowIcon);
        const QIcon::Mode mode = !isEnabled() ? QIcon::Disabled : underMouse() ? QIcon::Active : QIcon::Normal;
        icon().paint(&p, iconRect, Qt::AlignCenter, mode, isChecked() ? QIcon::On : QIcon::Off);

        const int left = iconRect.right() + 1 + kRowGap;
        const int right = width() - (popupMode() != DelayedPopup && menu() ? kRowArrow : kRowPad);
        p.setPen(!isEnabled() ? themeColor("disabled") : isChecked() ? themeColor("checkedText") : themeColor("text"));
        p.drawText(QRect(left, 0, std::max(0, right - left), height()), Qt::AlignLeft | Qt::AlignVCenter,
                   fontMetrics().elidedText(text(), Qt::ElideRight, std::max(0, right - left)));
    }
};

/** Makes `b` run the action: label, tooltip, checked state and option box. */
QToolButton* bindAction(QToolButton* b, const std::string& actionId, const QString& label)
{
    b->setText(labelFor(actionId, label));
    b->setToolTip(QString::fromStdString(actions::tooltip(actionId)));
    b->setAccessibleName(b->text());
    b->setProperty(kActionProperty, QString::fromStdString(actionId));
    QObject::connect(b, &QToolButton::clicked, b, [actionId] { actions::run(nlohmann::json(actionId)); });
    if (const Action* a = actions::find(actionId); a && a->checked)
    {
        b->setCheckable(true);
        b->setChecked(a->checked());
        // The action owns the state; the button only shows it.
        QObject::connect(b, &QToolButton::clicked, b, [b, actionId] {
            if (const Action* act = actions::find(actionId); act && act->checked)
                b->setChecked(act->checked());
        });
    }
    optionBox::withOptionBox(b, actionId, b->parentWidget());
    return b;
}

QToolButton* actionButton(const std::string& actionId, QWidget* parent, const QString& label)
{
    return bindAction(new QToolButton(parent), actionId, label);
}

void styleRow(QToolButton* b, const QString& iconName)
{
    b->setIcon(icon(iconName));
    b->setIconSize(QSize(kRowIcon, kRowIcon));
    b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    b->setFont(stepUp(b->font(), QFont::Medium));
    b->setFixedHeight(kRowHeight);
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setRole(b, "row");
}

QToolButton* rowButton(const std::string& actionId, const char* iconName, QWidget* parent, const QString& label)
{
    QToolButton* b = bindAction(new RowButton(parent), actionId, label);
    styleRow(b, iconName ? QString(iconName) : QString::fromStdString(actions::iconFor(actionId)));
    return b;
}

void addVariants(QToolButton* b, const std::vector<std::string>& variants)
{
    b->setPopupMode(QToolButton::MenuButtonPopup);
    b->setToolTip(b->toolTip().replace("Click corner, right-click", "Right-click"));
    auto* menu = new QMenu(b);
    for (const std::string& id : variants)
    {
        QAction* a = menu->addAction(labelFor(id, {}), [id] { actions::run(nlohmann::json(id)); });
        a->setToolTip(QString::fromStdString(actions::tooltip(id)));
        a->setData(QString::fromStdString(id));
    }
    menu->setToolTipsVisible(true);
    optionBox::decorateMenu(menu);
    b->setMenu(menu);
}
} // namespace

void editInPlace(QWidget* over, const QString& text, std::function<void(const QString&)> commit)
{
    if (!over || !over->parentWidget())
        return;
    auto* edit = new QLineEdit(text, over->parentWidget());
    edit->setGeometry(over->geometry());
    edit->selectAll();
    edit->show();
    edit->raise();
    edit->setFocus();
    // editingFinished fires again when the box loses focus on its way out.
    auto done = std::make_shared<bool>(false);
    auto close = [edit, done] {
        *done = true;
        edit->deleteLater();
    };
    QObject::connect(new QShortcut(Qt::Key_Escape, edit, nullptr, nullptr, Qt::WidgetShortcut), &QShortcut::activated, edit, close);
    QObject::connect(edit, &QLineEdit::editingFinished, edit, [edit, done, close, text, commit = std::move(commit)] {
        if (*done)
            return;
        const QString to = edit->text().trimmed();
        close();
        if (!to.isEmpty() && to != text)
            commit(to);
    });
}

void setRole(QWidget* w, const char* role)
{
    w->setProperty("role", role);
    w->style()->unpolish(w);
    w->style()->polish(w);
}

QWidget* section(const QString& title, QWidget* content, QWidget* parent, const char* prefsKey, bool openByDefault, QToolButton** headerOut)
{
    auto* box = new QWidget(parent);
    box->setAttribute(Qt::WA_StyledBackground);
    box->setProperty("plain", true);
    setRole(box, "section");
    auto* v = new QVBoxLayout(box);
    v->setContentsMargins(0, 6, 0, 4);
    v->setSpacing(2);
    auto* header = new QToolButton(box);
    header->setText(title);
    header->setFont(stepUp(header->font(), QFont::DemiBold));
    header->setCheckable(true);
    header->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    header->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    header->setIconSize(QSize(14, 14));
    setRole(header, "sectionHeader");
    const std::string key = std::string(prefsKey) + "/" + title.toStdString();
    const bool open = !PrefStore::get().value<bool>("general", key, !openByDefault);
    header->setChecked(open);
    header->setIcon(icon(open ? "chevron-down" : "chevron-right"));
    content->setParent(box);
    content->setVisible(open);
    QObject::connect(header, &QToolButton::toggled, content, [header, content, key](bool on) {
        content->setVisible(on);
        header->setIcon(icon(on ? "chevron-down" : "chevron-right"));
        PrefStore::get().set("general", key, !on);
    });
    panelDefaults::addResetMenu(header, content);
    v->addWidget(header);
    v->addWidget(content, 1);
    // Keeps a collapsed header at the top when the section is given extra height.
    v->addStretch(0);
    if (headerOut)
        *headerOut = header;
    return box;
}

QToolButton* tile(const std::string& actionId, const char* iconName, QWidget* parent, const QString& label)
{
    QToolButton* b = actionButton(actionId, parent, label);
    b->setIcon(icon(iconName ? QString(iconName) : QString::fromStdString(actions::iconFor(actionId))));
    b->setIconSize(QSize(24, 24));
    b->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
    b->setFixedHeight(58);
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setRole(b, "tile");
    return b;
}

QToolButton* push(const std::string& actionId, QWidget* parent, const QString& label)
{
    QToolButton* b = actionButton(actionId, parent, label);
    b->setToolButtonStyle(Qt::ToolButtonTextOnly);
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setRole(b, "push");
    return b;
}

QToolButton* row(const std::string& actionId, const char* iconName, QWidget* parent, const QString& label)
{
    return rowButton(actionId, iconName, parent, label);
}

QToolButton* plainRow(const QString& label, const char* iconName, const QString& tip, QWidget* parent)
{
    auto* b = new RowButton(parent);
    b->setText(label);
    b->setToolTip(tip);
    b->setAccessibleName(label);
    styleRow(b, iconName);
    return b;
}

QToolButton* split(const std::string& actionId, const std::vector<std::string>& variants, QWidget* parent, const QString& label)
{
    QToolButton* b = push(actionId, parent, label);
    addVariants(b, variants);
    return b;
}

QToolButton* splitRow(const std::string& actionId, const std::vector<std::string>& variants, const char* iconName, QWidget* parent,
                      const QString& label)
{
    QToolButton* b = rowButton(actionId, iconName, parent, label);
    addVariants(b, variants);
    return b;
}

QToolButton* overflow(const std::vector<std::string>& actionIds, QWidget* parent)
{
    auto* b = new QToolButton(parent);
    b->setIcon(icon("dots"));
    b->setText(QString("%1 more").arg(actionIds.size()));
    b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    b->setPopupMode(QToolButton::InstantPopup);
    b->setToolTip("More commands, also in the menus and Ctrl+T search");
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    b->setFixedHeight(kRowHeight);
    setRole(b, "overflow");
    auto* menu = new QMenu(b);
    menu->setToolTipsVisible(true);
    QObject::connect(menu, &QMenu::aboutToShow, menu, [menu, actionIds] {
        menu->clear();
        for (const std::string& id : actionIds)
            if (actions::find(id))
            {
                QAction* a = menu->addAction(icon(QString::fromStdString(actions::iconFor(id))), labelFor(id, {}),
                                             [id] { actions::run(nlohmann::json(id)); });
                a->setToolTip(QString::fromStdString(actions::tooltip(id)));
                a->setData(QString::fromStdString(id));
                a->setEnabled(actions::isEnabled(nlohmann::json(id)));
            }
        optionBox::decorateMenu(menu);
    });
    b->setMenu(menu);
    b->setVisible(!actionIds.empty());
    return b;
}

QWidget* grid(const std::vector<QWidget*>& items, int columns, QWidget* parent)
{
    auto* w = new QWidget(parent);
    auto* g = new QGridLayout(w);
    g->setContentsMargins(0, 0, 0, 0);
    g->setSpacing(2);
    for (size_t i = 0; i < items.size(); ++i)
    {
        items[i]->setParent(w);
        g->addWidget(items[i], int(i) / columns, int(i) % columns);
    }
    for (int c = 0; c < columns; ++c)
        g->setColumnStretch(c, 1);
    return w;
}

Segmented::Segmented(QWidget* parent) : QWidget(parent)
{
    setAttribute(Qt::WA_StyledBackground);
    setRole(this, "segmented");
    mRow = new QHBoxLayout(this);
    mRow->setContentsMargins(2, 2, 2, 2);
    mRow->setSpacing(2);
    mGroup = new QButtonGroup(this);
    mGroup->setExclusive(true);
    connect(mGroup, &QButtonGroup::idClicked, this, &Segmented::picked);
}

QToolButton* Segmented::add(const QString& text, const QString& iconName, const QString& tip, int id)
{
    auto* b = new QToolButton(this);
    b->setCheckable(true);
    if (!iconName.isEmpty())
    {
        b->setIcon(icon(iconName));
        b->setToolButtonStyle(text.isEmpty() ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextBesideIcon);
    }
    if (!text.isEmpty())
        b->setText(text);
    b->setToolTip(tip);
    b->setAccessibleName(text.isEmpty() ? tip : text);
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    // Qt squashes the icon's pixmap into whatever width is left inside the padding, so an icon-only segment keeps its icon's width.
    if (text.isEmpty() && !iconName.isEmpty())
    {
        b->setProperty("iconOnly", true);
        b->setMinimumWidth(b->iconSize().width() + 8);
    }
    setRole(b, "segment");
    mGroup->addButton(b, id);
    mRow->addWidget(b, 1);
    return b;
}

void Segmented::setCurrent(int id)
{
    if (QAbstractButton* b = mGroup->button(id); b && !b->isChecked())
        b->setChecked(true);
}

void Segmented::clearCurrent()
{
    // An exclusive group never lets its last checked button go, so exclusivity lifts for the uncheck.
    mGroup->setExclusive(false);
    for (QAbstractButton* b : mGroup->buttons())
        b->setChecked(false);
    mGroup->setExclusive(true);
}

int Segmented::current() const
{
    return mGroup->checkedId();
}

QDoubleSpinBox* valueField(double lo, double hi, int decimals, const QString& unit, QWidget* parent)
{
    auto* s = new QDoubleSpinBox(parent);
    s->setRange(lo, hi);
    s->setDecimals(decimals);
    s->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    s->setButtonSymbols(QAbstractSpinBox::NoButtons);
    s->setKeyboardTracking(false);
    if (!unit.isEmpty())
        s->setSuffix(" " + unit);
    s->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    // Qt sizes a spin box's minimum to fit its largest value, which pins panels wide; values scroll in a narrow field.
    s->setMinimumWidth(kValueFieldMinWidth);
    return s;
}

SliderField::SliderField(QWidget* parent) : QDoubleSpinBox(parent)
{
    setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    setButtonSymbols(QAbstractSpinBox::NoButtons);
    setKeyboardTracking(false);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setMinimumWidth(kValueFieldMinWidth);
    setRole(this, "slider");
    connect(this, &QDoubleSpinBox::valueChanged, this, qOverload<>(&QWidget::update));
}

void SliderField::setFillRange(double lo, double hi)
{
    mFill = std::pair{lo, hi};
    update();
}

double SliderField::fillMin() const { return mFill ? std::max(mFill->first, minimum()) : minimum(); }

double SliderField::fillMax() const { return mFill ? std::min(mFill->second, maximum()) : maximum(); }

void SliderField::paintEvent(QPaintEvent* e)
{
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        QPainterPath clip;
        clip.addRoundedRect(r, 4, 4);
        p.setClipPath(clip);
        p.fillRect(rect(), underMouse() ? themeColor("hover") : themeColor("input"));
        const double span = fillMax() - fillMin();
        const double f = span > 0 ? std::clamp((value() - fillMin()) / span, 0.0, 1.0) : 0.0;
        p.fillRect(QRectF(0, 0, width() * f, height()), themeColor("sliderFill"));
    }
    QDoubleSpinBox::paintEvent(e);
}

QDoubleSpinBox* axisField(char axis, double lo, double hi, int decimals, const QString& unit, QWidget* parent)
{
    QDoubleSpinBox* s = valueField(lo, hi, decimals, unit, parent);
    setRole(s, "axis");
    auto* letter = new QLabel(QString(QChar(axis)), s);
    letter->setAttribute(Qt::WA_TransparentForMouseEvents);
    const char* token = axis == 'X' ? "axisX" : axis == 'Y' ? "axisY" : "axisZ";
    // The letter carries the axis with colour off; the hue only speeds reading it.
    letter->setStyleSheet(QString("color: %1; font-weight: 600; background: transparent;").arg(themeColor(token).name()));
    letter->setProperty("lilaRawColors", true);
    letter->move(7, 0);
    letter->setFixedHeight(22);
    letter->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    return s;
}

QWidget* vectorField(std::vector<QDoubleSpinBox*>& out, double lo, double hi, int decimals, const QString& unit, QWidget* parent)
{
    auto* w = new QWidget(parent);
    auto* h = new QHBoxLayout(w);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(2);
    out.clear();
    for (char axis : {'X', 'Y', 'Z'})
    {
        QDoubleSpinBox* f = axisField(axis, lo, hi, decimals, unit, w);
        h->addWidget(f, 1);
        out.push_back(f);
    }
    return w;
}
namespace
{
class ScrollWidthFit : public QObject
{
public:
    explicit ScrollWidthFit(QScrollArea* scroll) : QObject(scroll), mScroll(scroll) {}

protected:
    bool eventFilter(QObject* obj, QEvent* e) override
    {
        if (e->type() == QEvent::LayoutRequest || e->type() == QEvent::Show)
            if (QWidget* content = mScroll->widget(); content && obj == content)
            {
                const int w = content->minimumSizeHint().width() + mScroll->verticalScrollBar()->sizeHint().width() + mScroll->frameWidth() * 2;
                if (mScroll->minimumWidth() != w)
                    mScroll->setMinimumWidth(w);
            }
        return false;
    }

private:
    QScrollArea* mScroll;
};
} // namespace

void fitScrollWidth(QScrollArea* scroll)
{
    if (QWidget* content = scroll->widget())
        content->installEventFilter(new ScrollWidthFit(scroll));
}

namespace
{
constexpr const char* kPresetsProperty = "lilaPresets";
constexpr int kPresetArrowWidth = 16;
constexpr int kPresetStepWidth = 12;
constexpr int kPresetButtonsWidth = kPresetArrowWidth + kPresetStepWidth;

std::vector<double> presetsOf(const QAbstractSpinBox* box)
{
    std::vector<double> out;
    for (const QVariant& v : box->property(kPresetsProperty).toList())
        out.push_back(v.toDouble());
    return out;
}

double spinValue(const QAbstractSpinBox* box)
{
    if (auto* d = qobject_cast<const QDoubleSpinBox*>(box))
        return d->value();
    if (auto* i = qobject_cast<const QSpinBox*>(box))
        return i->value();
    return 0.0;
}

void setSpinValue(QAbstractSpinBox* box, double v)
{
    if (auto* d = qobject_cast<QDoubleSpinBox*>(box))
        d->setValue(v);
    else if (auto* i = qobject_cast<QSpinBox*>(box))
        i->setValue(int(std::lround(v)));
}

QString presetText(const QAbstractSpinBox* box, double v)
{
    if (auto* d = qobject_cast<const QDoubleSpinBox*>(box))
        return d->textFromValue(v) + d->suffix();
    if (auto* i = qobject_cast<const QSpinBox*>(box))
        return QString::number(std::lround(v)) + i->suffix();
    return QString::number(v);
}

/** Wheel and arrow keys step presets; the step buttons and chevron follow the field's right edge. */
class PresetStepper : public QObject
{
public:
    PresetStepper(QAbstractSpinBox* box, QWidget* buttons) : QObject(box), mBox(box), mButtons(buttons) {}

protected:
    bool eventFilter(QObject*, QEvent* e) override
    {
        switch (e->type())
        {
        case QEvent::Resize:
        case QEvent::Show:
            mButtons->setGeometry(mBox->width() - kPresetButtonsWidth - 2, 2, kPresetButtonsWidth, std::max(0, mBox->height() - 4));
            return false;
        case QEvent::Wheel:
        {
            const int dy = static_cast<QWheelEvent*>(e)->angleDelta().y();
            if (dy != 0)
                stepPresets(mBox, dy > 0 ? 1 : -1);
            return true;
        }
        case QEvent::KeyPress:
        {
            const int key = static_cast<QKeyEvent*>(e)->key();
            if (key == Qt::Key_Up || key == Qt::Key_PageUp || key == Qt::Key_Down || key == Qt::Key_PageDown)
            {
                stepPresets(mBox, key == Qt::Key_Up || key == Qt::Key_PageUp ? 1 : -1);
                return true;
            }
            return false;
        }
        default: return false;
        }
    }

private:
    QAbstractSpinBox* mBox;
    QWidget* mButtons;
};

QToolButton* presetButton(QWidget* parent, const char* iconName, int iconSize, const QString& tip)
{
    auto* b = new QToolButton(parent);
    b->setIcon(icon(iconName));
    b->setIconSize(QSize(iconSize, iconSize));
    b->setAutoRaise(true);
    b->setFocusPolicy(Qt::NoFocus);
    b->setCursor(Qt::ArrowCursor);
    b->setToolTip(tip);
    b->setStyleSheet("QToolButton { border: none; background: transparent; padding: 0; }");
    return b;
}
} // namespace

void setPresets(QAbstractSpinBox* box, std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    QVariantList list;
    for (double v : values)
        list.push_back(v);
    const bool had = box->property(kPresetsProperty).isValid();
    box->setProperty(kPresetsProperty, list);
    if (had)
        return;
    box->setButtonSymbols(QAbstractSpinBox::NoButtons);
    auto* buttons = new QWidget(box);
    buttons->setObjectName("presetButtons");
    auto* steps = new QVBoxLayout;
    steps->setContentsMargins(0, 0, 0, 0);
    steps->setSpacing(0);
    auto* up = presetButton(buttons, "caret-up", 10, "Next preset (wheel, Up)");
    up->setObjectName("presetUp");
    auto* down = presetButton(buttons, "caret-down", 10, "Previous preset (wheel, Down)");
    down->setObjectName("presetDown");
    for (QToolButton* b : {up, down})
    {
        b->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        b->setFixedWidth(kPresetStepWidth);
        steps->addWidget(b);
    }
    QObject::connect(up, &QToolButton::clicked, box, [box] { stepPresets(box, 1); });
    QObject::connect(down, &QToolButton::clicked, box, [box] { stepPresets(box, -1); });
    auto* arrow = presetButton(buttons, "chevron-down", 12, "Presets");
    arrow->setObjectName("presetArrow");
    arrow->setFixedWidth(kPresetArrowWidth);
    arrow->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    auto* row = new QHBoxLayout(buttons);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(0);
    row->addLayout(steps);
    row->addWidget(arrow);
    if (auto* edit = box->findChild<QLineEdit*>())
        edit->setTextMargins(0, 0, kPresetButtonsWidth, 0);
    QObject::connect(arrow, &QToolButton::clicked, box, [box, arrow] {
        QMenu menu;
        const double current = spinValue(box);
        for (double v : presetsOf(box))
        {
            QAction* a = menu.addAction(presetText(box, v), box, [box, v] { setSpinValue(box, v); });
            a->setCheckable(true);
            a->setChecked(std::abs(v - current) < 1e-9);
        }
        menu.exec(arrow->mapToGlobal(QPoint(arrow->width() - menu.sizeHint().width(), arrow->height())));
    });
    box->installEventFilter(new PresetStepper(box, buttons));
}

bool stepPresets(QAbstractSpinBox* box, int steps)
{
    const std::vector<double> values = presetsOf(box);
    if (values.empty() || !box->isEnabled() || box->isReadOnly())
        return !values.empty();
    const double v = spinValue(box);
    const double eps = 1e-9 * std::max(1.0, std::abs(v));
    // From a value between presets, the first step lands on the neighbouring preset.
    ptrdiff_t i = 0;
    if (steps > 0)
    {
        i = std::upper_bound(values.begin(), values.end(), v + eps) - values.begin();
        i += steps - 1;
    }
    else if (steps < 0)
    {
        i = std::lower_bound(values.begin(), values.end(), v - eps) - values.begin() - 1;
        i += steps + 1;
    }
    else
        return true;
    setSpinValue(box, values[size_t(std::clamp<ptrdiff_t>(i, 0, ptrdiff_t(values.size()) - 1))]);
    return true;
}

namespace
{
class CycleBack : public QObject
{
public:
    CycleBack(QAbstractButton* button, std::function<void(int)> step) : QObject(button), mStep(std::move(step)) {}

protected:
    bool eventFilter(QObject* watched, QEvent* e) override
    {
        auto* b = static_cast<QAbstractButton*>(watched);
        if (e->type() == QEvent::MouseButtonPress || e->type() == QEvent::MouseButtonRelease || e->type() == QEvent::MouseButtonDblClick)
        {
            auto* me = static_cast<QMouseEvent*>(e);
            if (me->button() != Qt::RightButton)
                return false;
            if (e->type() == QEvent::MouseButtonRelease && b->isEnabled() && b->rect().contains(me->position().toPoint()))
                mStep(-1);
            return true;
        }
        return false;
    }

private:
    std::function<void(int)> mStep;
};
} // namespace

void cycle(QAbstractButton* button, std::function<void(int)> step)
{
    button->setContextMenuPolicy(Qt::PreventContextMenu);
    button->installEventFilter(new CycleBack(button, step));
    QObject::connect(button, &QAbstractButton::clicked, button, [step] { step(1); });
}

namespace
{
class HeightGrip final : public QWidget
{
public:
    HeightGrip(QWidget* target, std::string key, int minHeight, QWidget* parent)
        : QWidget(parent), mTarget(target), mKey(std::move(key)), mMin(minHeight)
    {
        setFixedHeight(6);
        setCursor(Qt::SizeVerCursor);
        setToolTip("Drag to resize");
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QColor c = themeColor(underMouse() || mPress ? "dimText" : "border");
        // A short centred handle: enough to find, no full-width rule.
        p.setPen(QPen(c, 2.0, Qt::SolidLine, Qt::RoundCap));
        const int y = height() / 2;
        p.drawLine(width() / 2 - 12, y, width() / 2 + 12, y);
    }
    void enterEvent(QEnterEvent*) override { update(); }
    void leaveEvent(QEvent*) override { update(); }
    void mousePressEvent(QMouseEvent* e) override
    {
        if (e->button() != Qt::LeftButton || !mTarget)
            return;
        mPress = e->globalPosition().y();
        mFrom = mTarget->height();
        update();
    }
    void mouseMoveEvent(QMouseEvent* e) override
    {
        if (!mPress || !mTarget)
            return;
        mTarget->setFixedHeight(std::max(mMin, mFrom + int(e->globalPosition().y() - *mPress)));
    }
    void mouseReleaseEvent(QMouseEvent*) override
    {
        if (!mPress || !mTarget)
            return;
        mPress.reset();
        PrefStore::get().set("general", mKey, mTarget->height());
        update();
    }

private:
    QPointer<QWidget> mTarget;
    std::string mKey;
    int mMin;
    std::optional<double> mPress;
    int mFrom = 0;
};
} // namespace

QWidget* heightGrip(QWidget* target, const char* prefKey, int defaultHeight, int minHeight, QWidget* parent)
{
    target->setFixedHeight(std::max(minHeight, PrefStore::get().value<int>("general", prefKey, defaultHeight)));
    return new HeightGrip(target, prefKey, minHeight, parent);
}

QIcon tintedIcon(const QString& name, const char* colorToken, int size)
{
    QIcon out;
    for (qreal dpr : {1.0, 2.0})
    {
        QPixmap pm = icon(name).pixmap(QSize(size, size), dpr);
        {
            QPainter p(&pm);
            p.setCompositionMode(QPainter::CompositionMode_SourceIn);
            p.fillRect(pm.rect(), themeColor(colorToken));
        }
        out.addPixmap(pm);
    }
    return out;
}

QWidget* warningBanner(QWidget* parent)
{
    auto* w = new QFrame(parent);
    w->setObjectName("warningBanner");
    const QColor c = themeColor("issueWarning");
    w->setStyleSheet(QString("QFrame#warningBanner { background: rgba(%1, %2, %3, 40); border: none; border-left: 3px solid %4; }"
                             "QFrame#warningBanner QLabel { background: transparent; border: none; }")
                         .arg(c.red())
                         .arg(c.green())
                         .arg(c.blue())
                         .arg(c.name()));
    w->setProperty("lilaRawColors", true);
    auto* h = new QHBoxLayout(w);
    h->setContentsMargins(8, 6, 8, 6);
    h->setSpacing(8);
    auto* glyph = new QLabel(w);
    glyph->setPixmap(tintedIcon("alert-triangle", "issueWarning").pixmap(16, 16));
    h->addWidget(glyph, 0, Qt::AlignTop);
    auto* text = new QLabel(w);
    text->setObjectName("warningText");
    text->setWordWrap(true);
    text->setTextFormat(Qt::PlainText);
    h->addWidget(text, 1);
    w->setVisible(false);
    return w;
}

void setWarning(QWidget* banner, const QString& text)
{
    if (auto* l = banner->findChild<QLabel*>("warningText"))
        l->setText(text);
    banner->setVisible(!text.isEmpty());
}
} // namespace lila::ui::controls
