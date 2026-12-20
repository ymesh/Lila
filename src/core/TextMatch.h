#pragma once

#include "core/Export.h"

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace lila::textMatch
{
/**
 * A search box query: whitespace separated terms, all of which must appear (ASCII case-insensitive) somewhere in the
 * searched text. An empty or all-whitespace query matches everything.
 */
class LILA_FOUNDATION_API Query
{
public:
    explicit Query(std::string_view text);

    bool empty() const { return mTerms.empty(); }
    const std::vector<std::string>& terms() const { return mTerms; }

    /** True when every term occurs in at least one of the fields. */
    bool matches(std::initializer_list<std::string_view> fields) const;
    bool matches(const std::vector<std::string>& fields) const;

private:
    std::vector<std::string> mTerms;
};

/** ASCII lowercase copy. */
LILA_FOUNDATION_API std::string lower(std::string_view s);

/** True when s holds a wildcard glob() reads: `*`, `?` or `[`. */
LILA_FOUNDATION_API bool isGlob(std::string_view s);

/**
 * ASCII case-insensitive glob over the whole text: `*` any run, `?` one character, `[abc]` `[a-z]` a class and
 * `[!a-z]` or `[^a-z]` its complement. An unclosed `[` is a literal.
 */
LILA_FOUNDATION_API bool glob(std::string_view pattern, std::string_view text);
} // namespace lila::textMatch
