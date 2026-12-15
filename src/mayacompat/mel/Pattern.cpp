#include "mayacompat/mel/Pattern.h"

#include "ops/Command.h"

#include <bitset>
#include <memory>
#include <vector>

namespace lila::mayacompat::mel
{
namespace patternimpl
{
struct Atom
{
    enum Kind : uint8_t
    {
        Set,
        Begin,
        End,
        Group,
    };
    Kind kind = Set;
    std::bitset<256> set;
    std::vector<Atom> items; // of a Group
    bool optional = false;
    bool repeat = false;
};

/** Reads a [...] class, `i` on the '['; leaves `i` after the ']'. False when it is not closed. */
bool readClass(std::string_view p, size_t& i, bool escapes, std::bitset<256>& set)
{
    size_t k = i + 1;
    const bool negated = k < p.size() && (p[k] == '^' || (!escapes && p[k] == '!'));
    if (negated)
        ++k;
    const size_t first = k;
    set.reset();
    for (; k < p.size() && (p[k] != ']' || k == first); ++k)
    {
        if (escapes && p[k] == '\\' && k + 1 < p.size())
            ++k;
        const auto lo = static_cast<unsigned char>(p[k]);
        auto hi = lo;
        if (k + 2 < p.size() && p[k + 1] == '-' && p[k + 2] != ']')
        {
            k += 2;
            hi = static_cast<unsigned char>(p[k]);
        }
        for (unsigned c = lo; c <= hi; ++c)
            set.set(c);
    }
    if (k >= p.size())
        return false;
    if (negated)
        set.flip();
    i = k + 1;
    return true;
}

std::vector<Atom> compile(std::string_view p, size_t& i, bool nested)
{
    std::vector<Atom> out;
    while (i < p.size())
    {
        const char c = p[i];
        if (nested && c == ')')
            return out;
        const bool quantifier = c == '*' || c == '+' || c == '?';
        if (quantifier && !out.empty() && (out.back().kind == Atom::Set || out.back().kind == Atom::Group))
        {
            out.back().optional = out.back().optional || c != '+';
            out.back().repeat = out.back().repeat || c != '?';
            ++i;
            continue;
        }
        Atom a;
        if (c == '^' && out.empty())
            a.kind = Atom::Begin;
        else if (c == '$' && (i + 1 == p.size() || (nested && p[i + 1] == ')')))
            a.kind = Atom::End;
        else if (c == '(')
        {
            a.kind = Atom::Group;
            a.items = compile(p, ++i, true);
            if (i >= p.size())
                throw CommandError("Unbalanced ( in a regular expression.");
        }
        else if (c == '[')
        {
            if (!readClass(p, i, true, a.set))
                throw CommandError("Unbalanced [ in a regular expression.");
            --i;
        }
        else if (c == '.')
            a.set.set();
        else
        {
            if (c == '\\' && i + 1 < p.size())
                ++i;
            a.set.set(static_cast<unsigned char>(p[i]));
        }
        ++i;
        out.push_back(std::move(a));
    }
    return out;
}

/** What is left to match after a list of atoms: the list around it. */
struct Next
{
    const std::vector<Atom>* atoms;
    size_t index;
    const Next* after;
    const Atom* loop = nullptr; // a repeated group that may run again
    size_t loopStart = 0;
};

struct Matcher
{
    std::string_view text;
    size_t end = 0;

    bool rest(const Next* n, size_t at)
    {
        if (!n)
        {
            end = at;
            return true;
        }
        if (n->loop)
        {
            // An empty pass would loop for ever.
            if (at > n->loopStart)
            {
                const Next again{n->atoms, n->index, n->after, n->loop, at};
                if (list(n->loop->items, 0, &again, at))
                    return true;
            }
            const Next plain{n->atoms, n->index, n->after};
            return rest(&plain, at);
        }
        return list(*n->atoms, n->index, n->after, at);
    }

    bool list(const std::vector<Atom>& atoms, size_t i, const Next* after, size_t at)
    {
        if (i == atoms.size())
            return rest(after, at);
        const Atom& a = atoms[i];
        switch (a.kind)
        {
        case Atom::Begin: return at == 0 && list(atoms, i + 1, after, at);
        case Atom::End: return at == text.size() && list(atoms, i + 1, after, at);
        case Atom::Group:
        {
            const Next next{&atoms, i + 1, after, a.repeat ? &a : nullptr, at};
            return list(a.items, 0, &next, at) || (a.optional && list(atoms, i + 1, after, at));
        }
        case Atom::Set: break;
        }
        const size_t most = a.repeat ? text.size() - at : 1;
        size_t n = 0;
        while (n < most && at + n < text.size() && a.set[static_cast<unsigned char>(text[at + n])])
            ++n;
        const size_t least = a.optional ? 0 : 1;
        for (size_t k = n + 1; k-- > least;)
            if (list(atoms, i + 1, after, at + k))
                return true;
        return false;
    }
};
} // namespace patternimpl

PatternMatch regexFind(std::string_view pattern, std::string_view text)
{
    size_t i = 0;
    const std::vector<patternimpl::Atom> atoms = patternimpl::compile(pattern, i, false);
    patternimpl::Matcher m{text};
    for (size_t at = 0; at <= text.size(); ++at)
        if (m.list(atoms, 0, nullptr, at))
            return {true, at, m.end};
    return {};
}

bool globMatch(std::string_view pattern, std::string_view text)
{
    size_t p = 0, t = 0, star = std::string_view::npos, resume = 0;
    while (t < text.size())
    {
        if (p < pattern.size() && pattern[p] == '*')
        {
            star = p++;
            resume = t;
            continue;
        }
        size_t next = p;
        std::bitset<256> set;
        bool matches = false;
        if (p < pattern.size())
        {
            if (pattern[p] == '[' && patternimpl::readClass(pattern, next, false, set))
                matches = set[static_cast<unsigned char>(text[t])];
            else
            {
                matches = pattern[p] == '?' || pattern[p] == text[t];
                next = p + 1;
            }
        }
        if (matches)
        {
            p = next;
            ++t;
        }
        else if (star != std::string_view::npos)
        {
            p = star + 1;
            t = ++resume;
        }
        else
            return false;
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}
} // namespace lila::mayacompat::mel
