#pragma once

#include "core/Export.h"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace lila::scene
{
struct NodeType;

enum class CaseStyle
{
    Any,
    Pascal,    // MyCube
    Camel,     // myCube
    Snake,     // my_cube
    UpperSnake // MY_CUBE
};

/** ASCII 0 to 9, whatever the locale. */
inline bool isDigit(char c) { return c >= '0' && c <= '9'; }

/** Splits any of myCube, MyCube, my_cube, my-cube, "my cube", HTTPServer2 into words. */
LILA_SCENE_API std::vector<std::string> splitWords(std::string_view name);
/** Which underscores PascalCase and camelCase keep. */
struct Underscores
{
    bool allow = false;
    /** Only the ones before trailing suffixes (or numbers): Arm_L and Wheel_LF stay, Dog_Leg_B becomes DogLeg_B. */
    bool suffixesOnly = true;
    std::vector<std::string> suffixes; // matched ignoring case and written as listed
};

/** With underscores allowed, PascalCase and camelCase case each kept underscore-separated part on its own (arm_l is Arm_L). */
LILA_SCENE_API std::string applyCase(std::string_view name, CaseStyle style, const Underscores& underscores = {});
LILA_SCENE_API CaseStyle parseCaseStyle(std::string_view s);

/**
 * Naming rules, resolved setting by setting (see naming::settings): your preferences, then the workspace's
 * .lila/naming.json, then the scene's own:
 *   enabled: bool
 *   mode: "fix" (rewrite to match) | "warn" | "block"
 *   rules: { "<nodeType>": "snake_case" | "PascalCase" | ..., "*": default }
 *   prefixes: "SM, SKM, ..." or ["SM", ...]   may lead the name before an underscore, matched ignoring case, written as listed
 *   uniqueNames: bool   names unique across the whole scene; off, only among siblings (paths tell them apart)
 *   allowUnderscores: { "<nodeType>": bool, "*": default }   PascalCase and camelCase keep typed underscores (Arm_L, not ArmL)
 *   underscoreSuffixesOnly: bool   kept underscores must come before a suffix or a number (Arm_L, not Dog_Leg_B)
 *   underscoreSuffixes: "L, R, ..." or ["L", "R", ...]   the suffixes that may follow an underscore
 * Namespaces and trailing digits are left alone.
 */
struct LILA_SCENE_API NamingPolicy
{
    bool enabled = false;
    enum class Mode
    {
        Fix,
        Warn,
        Block
    } mode = Mode::Fix;
    std::vector<std::pair<std::string, CaseStyle>> rules = {{"joint", CaseStyle::Snake}, {"*", CaseStyle::Pascal}}; // "*" last
    std::vector<std::string> prefixes;
    bool uniqueNames = false;
    std::vector<std::pair<std::string, bool>> allowUnderscores = {{"joint", true}, {"*", true}}; // "*" last
    bool underscoreSuffixesOnly = true;
    std::vector<std::string> underscoreSuffixes;

    static NamingPolicy fromJson(const nlohmann::json& j);
    static nlohmann::json defaults();

    CaseStyle styleFor(const NodeType& type) const;
    Underscores underscoresFor(const NodeType& type) const;
    /** What the name should be under this policy (may equal name). */
    std::string conform(const NodeType& type, std::string_view name) const;
};

namespace naming
{
/** Who a naming setting is for. Each overrides the ones before it, one setting at a time. */
enum class Scope
{
    User,      // the prefs file "naming"
    Workspace, // .lila/naming.json
    Scene,     // saved in the scene, as sceneData "naming"
};

/** Every setting as it stands with the scopes up to `top` applied. Settings a studio locks ignore them all. */
LILA_SCENE_API nlohmann::json settings(Scope top = Scope::Scene);
/** Only what a scope sets itself. */
LILA_SCENE_API nlohmann::json overrides(Scope scope);
/** Merges changes into a scope; a null goes back to the scope before it. The scene's are undoable. */
LILA_SCENE_API void set(Scope scope, const nlohmann::json& changes);
/** Drops everything a scope sets. */
LILA_SCENE_API void clear(Scope scope);
/** The narrowest scope that sets the key (a JSON pointer), or User. */
LILA_SCENE_API Scope scopeOf(const std::string& key);
} // namespace naming
} // namespace lila::scene
