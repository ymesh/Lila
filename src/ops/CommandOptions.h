#pragma once

#include "core/Export.h"

#include "ops/Command.h"

#include <functional>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

/**
 * Maya-style option boxes: the remembered settings of a command run from a menu, and the fields that edit them,
 * generated from the command's typed flags and docs. Values live in the "optionBoxes" pref file, one object per
 * command holding only the flags that differ from their defaults, so a changed registry default still applies.
 */
namespace lila::ops::options
{
enum class FieldKind : uint8_t
{
    Check,
    Int,
    Float,
    Choice,
    Text,
    Vec3,
    List, // comma separated text
};

struct Field
{
    std::string flag;
    std::string label;
    std::string section; // empty = the dialog's first, untitled group
    FieldKind kind = FieldKind::Text;
    /** What the command does when the flag is left out; for a flag with a null default, the kind's zero. */
    json defaultValue;
    std::vector<std::string> choices;
    std::vector<std::string> choiceLabels; // same size as choices
    /** Each choice's own doc, same size as choices; empty where neither an override nor the flag's doc gives one. */
    std::vector<std::string> choiceDocs;
    /** Each choice's group for the "grouped" editor, same size as choices; empty when the choices are not grouped. */
    std::vector<std::string> choiceGroups;
    std::string doc;
    double min = std::numeric_limits<double>::quiet_NaN();
    double max = std::numeric_limits<double>::quiet_NaN();
    /** The range a bounded field's slider covers when narrower than min..max (FlagDef::softMin/softMax); NaN for min/max. */
    double softMin = std::numeric_limits<double>::quiet_NaN();
    double softMax = std::numeric_limits<double>::quiet_NaN();
    double step = std::numeric_limits<double>::quiet_NaN();
    std::string suffix; // " cm", " deg"
    /** Values a number field offers in a menu and steps through on the wheel (FlagDef::presets); empty for none. */
    std::vector<double> presets;
    /**
     * A Text field's editor: "multiline" (a box of several lines), "code" (monospace, applied on Ctrl+Enter), "font" (font
     * pickers) or "uvSet" (the selected meshes' uv sets, given to every flag named uvSet); empty is one line. A Choice
     * field's editor: "segmented" (one strip of its values, for modes) or "grouped" (a long list picked by group, with a
     * search; the groups come from Override::choiceGroups); empty is a dropdown. A Vec3 field's: "whole" for whole
     * numbers; empty has decimals.
     */
    std::string editor;
    /** A Text or List field naming scene nodes: their type (FlagDef::nodeType), drawn as a node picker. */
    std::string nodeType;
};

/** Per-command layout tweaks on top of the generated fields; every member is optional. */
struct Override
{
    std::vector<std::string> order;  // these flags first, in this order; the rest follow in registry order
    std::vector<std::string> hidden; // never shown, never remembered
    std::vector<std::string> shown;  // shown although the generator would skip them (List flags)
    std::vector<std::string> adjust; // Vec3 flags the adjust-last-op popup edits too (it shows scalars only otherwise)
    std::vector<std::string> popupHidden; // flags the adjust-last-op popup leaves out though it could edit them
    std::map<std::string, std::string> labels;
    std::map<std::string, std::string> sections;
    /** flag -> (value, label). A Bool flag takes "true" and "false": a dropdown naming both states, still stored as a bool. */
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> choices;
    std::map<std::string, std::map<std::string, std::string>> choiceDocs;            // flag -> value -> its doc
    std::map<std::string, std::map<std::string, std::string>> choiceGroups;          // flag -> value -> its group
    struct Range
    {
        double min, max, step;
        std::string suffix;
    };
    std::map<std::string, Range> ranges;
    std::map<std::string, std::string> editors; // flag -> Field::editor
    std::map<std::string, std::vector<double>> presets; // flag -> Field::presets
    /** Buttons above the fields that fill some of them in, such as from the selection; values returns flag -> value. */
    struct Fill
    {
        std::string label;
        std::string tip;
        std::function<json()> values;
    };
    std::vector<Fill> fills;
    /** Text under a flag's field, worked out each time the box opens (what the flag would act on right now). */
    std::map<std::string, std::function<std::string()>> notes;
    /** Text under a flag's field worked out from the box's current values, again whenever a field changes. */
    std::map<std::string, std::function<std::string(const json& values)>> liveNotes;
    /**
     * A warning above the fields while it returns text, for something outside the box that replaces some of its settings
     * (a scene override). Worked out when the box opens and again as the scene changes; the flags in warned are disabled
     * while it shows.
     */
    std::function<std::string()> warning;
    std::vector<std::string> warned;
    /**
     * The option box shows the result in the viewports as its fields and the scene change, before Apply. Adjustable commands
     * only. Null is no preview; an object holds flags the preview sets to its own values, over the fields'.
     */
    json preview;
    /** Docs page the option box's help button opens ("curves?id=text"); empty for none. */
    std::string docs;
    /**
     * Fields that only apply under some values of another: flag -> (that flag, its values). The field is disabled
     * otherwise. A Bool flag's values are "true" and "false".
     */
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> enabledWhen;
    /** As enabledWhen, for the adjust-last-op popup only: the row is hidden otherwise. A flag in both needs both met. */
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> popupWhen;
    /**
     * Values of a flag that turn the command into an interactive tool: picking one in the adjust popup undoes the
     * operation, remembers the value as the option box's and runs the command's action again, which starts the tool.
     */
    std::map<std::string, std::vector<std::string>> popupToTool;
};

LILA_FOUNDATION_API void setOverride(const std::string& command, Override o);
/** Drops a command's override (its command went with the extension that made both). False when there was none. */
LILA_FOUNDATION_API bool clearOverride(std::string_view command);
LILA_FOUNDATION_API const Override* findOverride(std::string_view command);

/** "maxDistance" reads "Max Distance", "uvSet" reads "UV Set". */
LILA_FOUNDATION_API std::string prettyLabel(std::string_view camel);

/**
 * Allowed values spelled out in a flag doc: "closestPoint | pointIndex", "world, object, component or uv.".
 * Empty unless every listed value is a single word and the default (when given) is one of them.
 */
LILA_FOUNDATION_API std::vector<std::string> choicesFromDoc(std::string_view doc, const json& defaultValue = nullptr);

/**
 * What a doc describing several choices says about each, by index: "slerp: constant speed. smooth: cubic.",
 * "quads (a grid), fan or ngon", "linear steps each copy; radial turns them". Empty where it says nothing.
 */
LILA_FOUNDATION_API std::vector<std::string> choiceDocs(std::string_view doc, const std::vector<std::string>& choices);

/** The field a flag generates, before overrides. */
LILA_FOUNDATION_API Field fieldFor(const FlagDef& flag);

/** The editable fields of a command's option box, minus the flags `fixed` already sets (an action's own call). */
LILA_FOUNDATION_API std::vector<Field> fields(std::string_view command, const json& fixed = json::object());
LILA_FOUNDATION_API bool hasOptions(std::string_view command, const json& fixed = json::object());

/** The stored changes, {flag: value}. Flags naming scene nodes are kept for the open scene only, never in the prefs. */
LILA_FOUNDATION_API json saved(std::string_view command);
/** Every field's current value: the stored one, else its default. */
LILA_FOUNDATION_API json values(std::string_view command, const json& fixed = json::object());

/** Stores one value; setting it back to the default forgets it. */
LILA_FOUNDATION_API void setValue(std::string_view command, const std::string& flag, const json& value);
/** Drops every command's values that name scene nodes: another scene is open. */
LILA_FOUNDATION_API void forgetNodeValues();
/** Edit > Reset Settings. */
LILA_FOUNDATION_API void reset(std::string_view command);

/** `call` with the remembered values filled in under it; flags the call sets itself win. */
LILA_FOUNDATION_API json callWith(std::string_view command, const json& call = json::object());

inline constexpr const char* kPrefFile = "optionBoxes";
} // namespace lila::ops::options
