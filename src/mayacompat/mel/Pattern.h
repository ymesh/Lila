#pragma once

#include <string>
#include <string_view>

namespace lila::mayacompat::mel
{
struct PatternMatch
{
    bool found = false;
    size_t begin = 0, end = 0;
};

/**
 * MEL's regular expressions: . * + ? ^ $ [] () and \ to quote. '|' is a plain character, as it separates DAG paths. The
 * leftmost match, each repeat taking as much as it can.
 */
PatternMatch regexFind(std::string_view pattern, std::string_view text);

/** gmatch's patterns: * ? and []. The whole text must match. */
bool globMatch(std::string_view pattern, std::string_view text);
} // namespace lila::mayacompat::mel
