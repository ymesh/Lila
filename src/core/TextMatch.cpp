#include "core/TextMatch.h"

#include <algorithm>

namespace lila::textMatch
{
namespace
{
char lowerChar(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

bool containsLower(std::string_view haystack, std::string_view loweredNeedle)
{
    auto it = std::search(haystack.begin(), haystack.end(), loweredNeedle.begin(), loweredNeedle.end(),
                          [](char a, char b) { return lowerChar(a) == b; });
    return it != haystack.end();
}

template <typename Fields>
bool matchAll(const std::vector<std::string>& terms, const Fields& fields)
{
    return std::all_of(terms.begin(), terms.end(), [&](const std::string& term) {
        return std::any_of(std::begin(fields), std::end(fields), [&](std::string_view f) { return containsLower(f, term); });
    });
}

/** Matches the class starting at pattern[i] == '['; sets end to the index after ']'. False for an unclosed class. */
bool classMatch(std::string_view pattern, size_t i, char c, bool& hit, size_t& end)
{
    size_t j = i + 1;
    bool negate = j < pattern.size() && (pattern[j] == '!' || pattern[j] == '^');
    if (negate)
        ++j;
    size_t first = j;
    bool in = false;
    // A ']' straight after the opening is a member, not the close.
    for (; j < pattern.size() && (pattern[j] != ']' || j == first); ++j)
    {
        char lo = lowerChar(pattern[j]);
        char hi = lo;
        if (j + 2 < pattern.size() && pattern[j + 1] == '-' && pattern[j + 2] != ']')
        {
            hi = lowerChar(pattern[j + 2]);
            j += 2;
        }
        if (lowerChar(c) >= lo && lowerChar(c) <= hi)
            in = true;
    }
    if (j >= pattern.size())
        return false;
    end = j + 1;
    hit = in != negate;
    return true;
}
} // namespace

std::string lower(std::string_view s)
{
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), lowerChar);
    return out;
}

bool isGlob(std::string_view s)
{
    return s.find_first_of("*?[") != std::string_view::npos;
}

bool glob(std::string_view pattern, std::string_view text)
{
    size_t p = 0, t = 0;
    size_t starP = std::string_view::npos, starT = 0;
    while (t < text.size())
    {
        if (p < pattern.size() && pattern[p] == '*')
        {
            starP = p++;
            starT = t;
            continue;
        }
        if (p < pattern.size())
        {
            bool hit = false;
            size_t next = p + 1;
            if (pattern[p] != '[' || !classMatch(pattern, p, text[t], hit, next))
                hit = pattern[p] == '?' || lowerChar(pattern[p]) == lowerChar(text[t]);
            if (hit)
            {
                p = next;
                ++t;
                continue;
            }
        }
        if (starP == std::string_view::npos)
            return false;
        p = starP + 1;
        t = ++starT;
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}

Query::Query(std::string_view text)
{
    size_t i = 0;
    while (i < text.size())
    {
        while (i < text.size() && isSpace(text[i]))
            ++i;
        size_t start = i;
        while (i < text.size() && !isSpace(text[i]))
            ++i;
        if (i > start)
            mTerms.push_back(lower(text.substr(start, i - start)));
    }
}

bool Query::matches(std::initializer_list<std::string_view> fields) const { return matchAll(mTerms, fields); }

bool Query::matches(const std::vector<std::string>& fields) const { return matchAll(mTerms, fields); }
} // namespace lila::textMatch
