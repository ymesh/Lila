#include "mayacompat/mel/Pattern.h"
#include "mayacompat/mel/Runtime.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <utility>

namespace lila::mayacompat::mel
{
namespace stringimpl
{
constexpr const char* kSpace = " \t\n\r\f\v";

std::vector<std::string> split(const std::string& s, std::string_view separators)
{
    std::vector<std::string> out;
    for (size_t i = s.find_first_not_of(separators); i != std::string::npos;)
    {
        const size_t end = std::min(s.find_first_of(separators, i), s.size());
        out.push_back(s.substr(i, end - i));
        i = s.find_first_not_of(separators, end);
    }
    return out;
}

std::string stripped(const std::string& s)
{
    const size_t begin = s.find_first_not_of(kSpace);
    return begin == std::string::npos ? std::string() : s.substr(begin, s.find_last_not_of(kSpace) - begin + 1);
}

std::string replaced(std::string s, const std::string& from, const std::string& to)
{
    if (from.empty())
        return s;
    for (size_t i = s.find(from); i != std::string::npos; i = s.find(from, i + to.size()))
        s.replace(i, from.size(), to);
    return s;
}

/** The array a tokenizer fills, which must be the caller's own. */
Strings result(const Args& a, size_t i)
{
    if (a.value(i).type() != Type::StringArray)
        throw CommandError(std::format("{}: argument {} must be a string[] variable.", a.name, i + 1));
    return a.strings(i);
}

Value size(Args& a)
{
    a.count(1, 1);
    const Value v = a.value(0);
    if (isArray(v.type()))
        return int32_t(arraySize(v));
    if (v.type() == Type::String)
        return int32_t(v.as<std::string>().size());
    if (v.none())
        return 0;
    return v.type() == Type::Vector ? 3 : 1;
}

/** substring(s, first, last), counted from 1 and inclusive. */
Value substring(Args& a)
{
    a.count(3, 3);
    const std::string s = a.str(0);
    const int begin = std::max(a.integer(1), 1), end = std::min(a.integer(2), int32_t(s.size()));
    return begin > end ? std::string() : s.substr(size_t(begin - 1), size_t(end - begin + 1));
}

Value startString(Args& a)
{
    a.count(2, 2);
    return a.str(0).substr(0, size_t(std::max(a.integer(1), 0)));
}

Value endString(Args& a)
{
    a.count(2, 2);
    const std::string s = a.str(0);
    return s.substr(s.size() - std::min(size_t(std::max(a.integer(1), 0)), s.size()));
}

Value startsWith(Args& a)
{
    a.count(2, 2);
    return Value(a.str(0).starts_with(a.str(1)));
}

Value endsWith(Args& a)
{
    a.count(2, 2);
    return Value(a.str(0).ends_with(a.str(1)));
}

Value match(Args& a)
{
    a.count(2, 2);
    const std::string s = a.str(1);
    const PatternMatch m = regexFind(a.str(0), s);
    return s.substr(m.begin, m.end - m.begin);
}

Value gmatch(Args& a)
{
    a.count(2, 2);
    return Value(globMatch(a.str(1), a.str(0)));
}

/** substitute(pattern, s, replacement): the first match only. */
Value substitute(Args& a)
{
    a.count(3, 3);
    std::string s = a.str(1);
    const PatternMatch m = regexFind(a.str(0), s);
    if (m.found)
        s.replace(m.begin, m.end - m.begin, a.str(2));
    return s;
}

Value substituteAllString(Args& a)
{
    a.count(3, 3);
    return replaced(a.str(0), a.str(1), a.str(2));
}

/** tokenize(s[, separators], result) */
Value tokenize(Args& a)
{
    a.count(2, 3);
    std::vector<std::string> words = split(a.str(0), a.size() == 3 ? a.str(1) : std::string(kSpace));
    const int32_t n = int32_t(words.size());
    *result(a, a.size() - 1) = std::move(words);
    return n;
}

/** tokenizeList(s, result): words, or quoted runs of them. */
Value tokenizeList(Args& a)
{
    a.count(2, 2);
    const std::string s = a.str(0);
    std::vector<std::string> out;
    std::string word;
    bool quoted = false, any = false;
    for (const char c : s)
    {
        if (c == '"')
        {
            quoted = !quoted;
            any = true;
        }
        else if (!quoted && std::string_view(" \t\n\r,").find(c) != std::string_view::npos)
        {
            if (any)
                out.push_back(std::exchange(word, {}));
            any = false;
        }
        else
        {
            word += c;
            any = true;
        }
    }
    if (any)
        out.push_back(word);
    const int32_t n = int32_t(out.size());
    *result(a, 1) = std::move(out);
    return n;
}

Value stringToStringArray(Args& a)
{
    a.count(2, 2);
    return split(a.str(0), a.str(1));
}

Value compare(Args& a)
{
    a.count(2, 2);
    const int c = a.str(0).compare(a.str(1));
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

Value strip(Args& a)
{
    a.count(1, 1);
    return stripped(a.str(0));
}

Value upper(Args& a)
{
    a.count(1, 1);
    std::string s = a.str(0);
    for (char& c : s)
        c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

Value lower(Args& a)
{
    a.count(1, 1);
    std::string s = a.str(0);
    for (char& c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

Value capitalize(Args& a)
{
    a.count(1, 1);
    std::string s = a.str(0);
    if (!s.empty())
        s[0] = char(std::toupper(static_cast<unsigned char>(s[0])));
    return s;
}

/** "translateX" as "Translate X". */
Value interToUI(Args& a)
{
    a.count(1, 1);
    const std::string s = a.str(0);
    std::string out;
    for (size_t i = 0; i < s.size(); ++i)
    {
        const auto c = static_cast<unsigned char>(s[i]);
        const bool lowerBefore = i > 0 && !std::isupper(static_cast<unsigned char>(s[i - 1])) && std::isalnum(static_cast<unsigned char>(s[i - 1]));
        const bool lowerAfter = i > 0 && i + 1 < s.size() && std::islower(static_cast<unsigned char>(s[i + 1])) &&
                                std::isalpha(static_cast<unsigned char>(s[i - 1]));
        if (std::isupper(c) && (lowerBefore || lowerAfter))
            out += ' ';
        out += i == 0 ? char(std::toupper(c)) : char(c);
    }
    return out;
}

/** The characters as they are written in a quoted string. */
Value encodeString(Args& a)
{
    a.count(1, 1);
    std::string out;
    for (const char c : a.str(0))
        switch (c)
        {
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        case '\r': out += "\\r"; break;
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        default: out += c;
        }
    return out;
}

/** format -stringArg a -stringArg b "^1s and ^2s" */
Value format(Args& a)
{
    const std::vector<std::string> args = a.options("stringArg", "s");
    a.count(1, 1);
    const std::string f = a.str(0);
    std::string out;
    for (size_t i = 0; i < f.size(); ++i)
    {
        size_t end = i + 1;
        while (end < f.size() && std::isdigit(static_cast<unsigned char>(f[end])))
            ++end;
        if (f[i] != '^' || end == i + 1 || end >= f.size() || f[end] != 's')
        {
            out += f[i];
            continue;
        }
        const size_t n = size_t(std::atoi(f.c_str() + i + 1));
        if (n >= 1 && n <= args.size())
            out += args[n - 1];
        i = end;
    }
    return out;
}

/** The characters a node name may not hold replaced by underscores. */
Value validName(Args& a)
{
    a.count(1, 1);
    std::string s = a.str(0);
    for (char& c : s)
        if (!std::isalnum(static_cast<unsigned char>(c)))
            c = '_';
    if (!s.empty() && std::isdigit(static_cast<unsigned char>(s[0])))
        s.insert(s.begin(), '_');
    return s;
}

Value isValidName(Args& a)
{
    a.count(1, 1);
    const std::string s = a.str(0);
    bool ok = !s.empty() && !std::isdigit(static_cast<unsigned char>(s[0]));
    for (const char c : s)
        ok = ok && (std::isalnum(static_cast<unsigned char>(c)) || c == '_');
    return Value(ok);
}

Value shortName(Args& a)
{
    a.count(1, 1);
    const std::string s = a.str(0);
    return s.substr(s.rfind('|') + 1);
}

Value root(Args& a)
{
    a.count(1, 1);
    const std::string s = a.str(0);
    const size_t begin = s.starts_with("|") ? 1 : 0;
    return s.substr(0, s.find('|', begin));
}

Value plugNode(Args& a)
{
    a.count(1, 1);
    const std::string s = a.str(0);
    return s.substr(0, s.find('.'));
}

Value plugAttr(Args& a)
{
    a.count(1, 1);
    const std::string s = a.str(0);
    const size_t dot = s.find('.');
    return dot == std::string::npos ? std::string() : s.substr(dot + 1);
}
} // namespace stringimpl

void addStringBuiltins(std::unordered_map<std::string, BuiltinDef>& table)
{
    using namespace stringimpl;
    static constexpr BuiltinDef defs[] = {
        {"size", size},
        {"substring", substring},
        {"startString", startString},
        {"endString", endString},
        {"startsWith", startsWith},
        {"endsWith", endsWith},
        {"match", match},
        {"gmatch", gmatch},
        {"substitute", substitute},
        {"substituteAllString", substituteAllString},
        {"tokenize", tokenize},
        {"tokenizeList", tokenizeList},
        {"stringToStringArray", stringToStringArray},
        {"strcmp", compare},
        {"strip", strip},
        {"toupper", upper},
        {"tolower", lower},
        {"capitalizeString", capitalize},
        {"interToUI", interToUI},
        {"encodeString", encodeString},
        {"format", format},
        {"formValidObjectName", validName},
        {"isValidObjectName", isValidName},
        {"shortNameOf", shortName},
        {"rootOf", root},
        {"plugNode", plugNode},
        {"plugAttr", plugAttr},
    };
    for (const BuiltinDef& d : defs)
        table.emplace(d.name, d);
}
} // namespace lila::mayacompat::mel
