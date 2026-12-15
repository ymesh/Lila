#pragma once

#include "core/Export.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

/**
 * Live tokens in step text: {action:mesh.extrude} shows the learner's own binding and menu path for the action,
 * {attr:cube1.width} the attribute's label. Rebinding a key or switching keymap never makes a lesson wrong.
 */
namespace lila::learn::tokens
{
struct Token
{
    std::string kind; // action, attr, panel, command
    std::string arg;
    size_t begin = 0; // the braces included
    size_t end = 0;
};

LILA_SCENE_API std::vector<Token> parse(std::string_view text);

/** What a token reads as. The UI installs one that knows hotkeys and menus; without it the arg itself is shown. */
using Resolver = std::function<std::string(const Token&)>;
LILA_SCENE_API void setResolver(Resolver fn);

/** Text with every token replaced by what it reads as. */
LILA_SCENE_API std::string render(std::string_view text);
/** Text with every token replaced through fn. */
LILA_SCENE_API std::string render(std::string_view text, const Resolver& fn);
} // namespace lila::learn::tokens
