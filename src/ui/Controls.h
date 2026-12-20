#pragma once

#include "core/Export.h"

#include <QDoubleSpinBox>
#include <QToolButton>
#include <QWidget>

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class QButtonGroup;
class QHBoxLayout;
class QLabel;
class QScrollArea;

/**
 * The control vocabulary every panel is built from. Each control carries a "role" property the app style sheet styles
 * (Theme.cpp), so the look lives in one place:
 *
 *   section header   text with a chevron, no filled bar and no rule; spacing splits sections
 *   action row       icon beside label, no fill at rest, the active one edged in the accent; a toolkit's actions
 *   tool tile        icon over label, no fill at rest, for grids where the picture is the content (brushes, alphas)
 *   push button      label on the raised fill, for weekly actions
 *   split button     a push button whose arrow picks a variant to run
 *   overflow         "... N more", a menu of the rare actions
 *   segmented        an exclusive choice as one joined strip, the active segment the brightest fill
 *   value field      a drag field one step above the panel, numbers right-aligned, unit inside
 *   slider field     a value field with a fill showing where a bounded number sits in its range
 *   vector field     three value fields in a row, each with its axis letter in the axis colour
 *   cycle button     a button stepping through states, left click forward, right click back
 *
 * Buttons that run an action with an option box get the corner glyph (optionBox::withOptionBox).
 */
namespace lila::ui::controls
{
/** The property naming the action a button runs, which the Guide's Show and other "where is it" lookups find it by. */
inline constexpr const char* kActionProperty = "lilaAction";

/** A collapsible section: `content` under a text header. Collapsed state is remembered under prefsKey + "/" + title. */
LILA_UI_API QWidget* section(const QString& title, QWidget* content, QWidget* parent, const char* prefsKey, bool openByDefault = true,
                             QToolButton** headerOut = nullptr);

/** A tile running the action: icon over label. The label defaults to the action's own. */
LILA_UI_API QToolButton* tile(const std::string& actionId, const char* iconName, QWidget* parent, const QString& label = {});

/** A labelled button running the action. */
LILA_UI_API QToolButton* push(const std::string& actionId, QWidget* parent, const QString& label = {});

/** An action row running the action: icon beside label. A null icon uses the action's own (actions::iconFor). */
LILA_UI_API QToolButton* row(const std::string& actionId, const char* iconName, QWidget* parent, const QString& label = {});

/** An action row the panel wires itself, for actions it runs with its own arguments. */
LILA_UI_API QToolButton* plainRow(const QString& label, const char* iconName, const QString& tip, QWidget* parent);

/** A button running `actionId`, whose arrow lists `variants` (action ids) to run instead. */
LILA_UI_API QToolButton* split(const std::string& actionId, const std::vector<std::string>& variants, QWidget* parent, const QString& label = {});

/** split() drawn as an action row. */
LILA_UI_API QToolButton* splitRow(const std::string& actionId, const std::vector<std::string>& variants, const char* iconName, QWidget* parent,
                                  const QString& label = {});

/** "... N more": a menu of the actions, with their option boxes. Hidden when the list is empty. */
LILA_UI_API QToolButton* overflow(const std::vector<std::string>& actionIds, QWidget* parent);

/** A grid of tiles or buttons, `columns` wide, 2 px apart. */
LILA_UI_API QWidget* grid(const std::vector<QWidget*>& items, int columns, QWidget* parent);

/** An exclusive choice drawn as one strip. */
class LILA_UI_API Segmented : public QWidget
{
    Q_OBJECT

public:
    explicit Segmented(QWidget* parent = nullptr);
    /** Adds a segment with text or an icon (never both in one control), returning its button. */
    QToolButton* add(const QString& text, const QString& iconName, const QString& tip, int id);
    void setCurrent(int id);
    /** No segment current, for a mixed selection. */
    void clearCurrent();
    int current() const;

Q_SIGNALS:
    void picked(int id);

private:
    void restyle();

    QHBoxLayout* mRow;
    QButtonGroup* mGroup;
};

/** A number field: right-aligned, drag to scrub, unit as a suffix, no step buttons. */
LILA_UI_API QDoubleSpinBox* valueField(double lo, double hi, int decimals, const QString& unit, QWidget* parent);

/** A bounded number with a fill showing its place between minimum and maximum. */
/**
 * A thin bar under target that drags its height, like the edge of a list in a panel. The height is kept in the general
 * pref prefKey; minHeight is the least it goes to.
 */
LILA_UI_API QWidget* heightGrip(QWidget* target, const char* prefKey, int defaultHeight, int minHeight, QWidget* parent);

/** A bool property on a slider field: a drag lands on whole single steps (0.05, 0.1, ...) instead of moving freely. */
inline constexpr const char* kScrubSnapsToStep = "lilaScrubSnapsToStep";

class LILA_UI_API SliderField : public QDoubleSpinBox
{
public:
    explicit SliderField(QWidget* parent = nullptr);

    /** The range the fill and a drag cover when narrower than the field's minimum..maximum; typing still reaches those. */
    void setFillRange(double lo, double hi);
    double fillMin() const;
    double fillMax() const;

protected:
    void paintEvent(QPaintEvent* e) override;

private:
    std::optional<std::pair<double, double>> mFill;
};

/** A value field marked with its axis letter, in the axis colour, inside its left edge. */
LILA_UI_API QDoubleSpinBox* axisField(char axis, double lo, double hi, int decimals, const QString& unit, QWidget* parent);

/** Three axis fields in a row, equal widths. */
LILA_UI_API QWidget* vectorField(std::vector<QDoubleSpinBox*>& out, double lo, double hi, int decimals, const QString& unit, QWidget* parent);

/**
 * Gives a number field preset values: up/down buttons and a chevron inside its right edge step through and list them; the wheel, arrow keys and
 * middle-drag step from one to the next instead of by the single step. Any other value can still be typed.
 */
LILA_UI_API void setPresets(QAbstractSpinBox* box, std::vector<double> values);

/** Moves the field `steps` presets up (down when negative) from its value; false when it has no presets. */
LILA_UI_API bool stepPresets(QAbstractSpinBox* box, int steps);

/** Keeps the scroll area at least as wide as its content needs, so a narrow dock never clips a row of tiles. */
LILA_UI_API void fitScrollWidth(QScrollArea* scroll);

/**
 * Makes a click-to-cycle button step both ways: left click calls `step(+1)`, right click `step(-1)`. Use it for every
 * button that cycles through states, so right click always goes back.
 */
LILA_UI_API void cycle(QAbstractButton* button, std::function<void(int)> step);

/**
 * Opens a name box over `over` (a picker or label) holding text, all selected. Enter or leaving it calls commit with the
 * trimmed text when it is non-empty and changed; Esc closes it without a call.
 */
LILA_UI_API void editInPlace(QWidget* over, const QString& text, std::function<void(const QString&)> commit);

/** Sets a role property and re-polishes, for sheet rules keyed on it. */
LILA_UI_API void setRole(QWidget* w, const char* role);

/**
 * A warning strip for a setting outside the panel that replaces some of its own: a warning-tinted plate with a triangle
 * and wrapped text, hidden while the text is empty. The tint is issueWarning, which stays hued in Monotone.
 */
LILA_UI_API QWidget* warningBanner(QWidget* parent);
/** Sets a warningBanner's text, showing it, or hides it for empty text. */
LILA_UI_API void setWarning(QWidget* banner, const QString& text);
/** An icon drawn in one theme colour, such as issueWarning for a warning triangle. */
LILA_UI_API QIcon tintedIcon(const QString& name, const char* colorToken, int size = 16);
} // namespace lila::ui::controls
