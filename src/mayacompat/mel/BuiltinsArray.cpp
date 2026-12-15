#include "mayacompat/mel/Runtime.h"

#include <algorithm>
#include <format>

namespace lila::mayacompat::mel
{
namespace arrayimpl
{
template <class T> constexpr Type kArray = Type::StringArray;
template <> constexpr Type kArray<int32_t> = Type::IntArray;
template <> constexpr Type kArray<double> = Type::FloatArray;

template <class T> std::shared_ptr<std::vector<T>> list(const Args& a, size_t i)
{
    return a.array<std::shared_ptr<std::vector<T>>>(i, kArray<T>);
}

template <class T> T item(const Args& a, size_t i)
{
    if constexpr (std::is_same_v<T, std::string>)
        return a.str(i);
    else if constexpr (std::is_same_v<T, double>)
        return a.number(i);
    else
        return a.integer(i);
}

/** A list the built-in changes, which must be the caller's own. */
template <class T> std::shared_ptr<std::vector<T>> own(const Args& a, size_t i)
{
    if (a.value(i).type() != kArray<T>)
        throw CommandError(std::format("{}: argument {} must be a {} variable.", a.name, i + 1, typeName(kArray<T>)));
    return list<T>(a, i);
}

/** xArrayContains(item, list) */
template <class T> Value contains(Args& a)
{
    a.count(2, 2);
    const auto l = list<T>(a, 1);
    return Value(std::find(l->begin(), l->end(), item<T>(a, 0)) != l->end());
}

/** xArrayFind(item, from, list): the index, or -1. */
template <class T> Value indexOf(Args& a)
{
    a.count(3, 3);
    const auto l = list<T>(a, 2);
    const T wanted = item<T>(a, 0);
    for (size_t i = size_t(std::max(a.integer(1), 0)); i < l->size(); ++i)
        if ((*l)[i] == wanted)
            return int32_t(i);
    return -1;
}

template <class T> Value countOf(Args& a)
{
    a.count(2, 2);
    const auto l = list<T>(a, 1);
    return int32_t(std::count(l->begin(), l->end(), item<T>(a, 0)));
}

/** xArrayRemove(items, list): a list without any of the items. */
template <class T> Value remove(Args& a)
{
    a.count(2, 2);
    const auto items = list<T>(a, 0);
    std::vector<T> out;
    for (const T& v : *list<T>(a, 1))
        if (std::find(items->begin(), items->end(), v) == items->end())
            out.push_back(v);
    return out;
}

/** stringArrayRemoveExact(items, list): one copy removed for each item. */
Value removeExact(Args& a)
{
    a.count(2, 2);
    std::vector<std::string> out = *a.strings(1);
    for (const std::string& s : *a.strings(0))
        if (auto it = std::find(out.begin(), out.end(), s); it != out.end())
            out.erase(it);
    return out;
}

/** xArrayRemoveAtIndex(index, list), in place. */
template <class T> Value removeAt(Args& a)
{
    a.count(2, 2);
    const auto l = own<T>(a, 1);
    const int32_t i = a.integer(0);
    if (i < 0 || size_t(i) >= l->size())
        return Value(false);
    l->erase(l->begin() + i);
    return Value(true);
}

/** xArrayInsertAtIndex(index, list, item), in place; past the end pads the list. */
template <class T> Value insertAt(Args& a)
{
    a.count(3, 3);
    const auto l = own<T>(a, 1);
    const int32_t i = a.integer(0);
    if (i < 0)
        return Value(false);
    if (size_t(i) > l->size())
        l->resize(size_t(i));
    l->insert(l->begin() + i, item<T>(a, 2));
    return Value(true);
}

template <class T> Value unique(Args& a)
{
    a.count(1, 1);
    std::vector<T> out;
    for (const T& v : *list<T>(a, 0))
        if (std::find(out.begin(), out.end(), v) == out.end())
            out.push_back(v);
    return out;
}

template <class T> Value catenate(Args& a)
{
    a.count(2, 2);
    std::vector<T> out = *list<T>(a, 0);
    const auto more = list<T>(a, 1);
    out.insert(out.end(), more->begin(), more->end());
    return out;
}

template <class T> Value join(Args& a)
{
    a.count(2, 2);
    std::string out;
    const std::string separator = a.str(1);
    const auto l = list<T>(a, 0);
    for (size_t i = 0; i < l->size(); ++i)
        out += (i ? separator : std::string()) + toString(Value((*l)[i]));
    return out;
}

/** appendStringArray(list, more, count), in place. */
Value append(Args& a)
{
    a.count(2, 3);
    const auto to = own<std::string>(a, 0);
    const std::vector<std::string> from = *a.strings(1);
    const size_t n = a.size() > 2 ? size_t(std::max(a.integer(2), 0)) : from.size();
    to->insert(to->end(), from.begin(), from.begin() + ptrdiff_t(std::min(n, from.size())));
    return {};
}

Value addPrefix(Args& a)
{
    a.count(2, 2);
    std::vector<std::string> out = *a.strings(0);
    for (std::string& s : out)
        s.insert(0, a.str(1));
    return out;
}

/** stringAddPrefix(prefix, list) */
Value stringAddPrefix(Args& a)
{
    a.count(2, 2);
    std::vector<std::string> out = *a.strings(1);
    for (std::string& s : out)
        s.insert(0, a.str(0));
    return out;
}

Value removePrefix(Args& a)
{
    a.count(2, 2);
    std::vector<std::string> out = *a.strings(0);
    const std::string prefix = a.str(1);
    for (std::string& s : out)
        if (s.starts_with(prefix))
            s.erase(0, prefix.size());
    return out;
}

Value sort(Args& a)
{
    a.count(1, 1);
    Value v;
    const Value given = a.value(0);
    store(v, given);
    switch (v.type())
    {
    case Type::IntArray: std::sort(v.as<Ints>()->begin(), v.as<Ints>()->end()); break;
    case Type::FloatArray: std::sort(v.as<Floats>()->begin(), v.as<Floats>()->end()); break;
    case Type::StringArray: std::sort(v.as<Strings>()->begin(), v.as<Strings>()->end()); break;
    default: throw CommandError("sort: the argument must be an int, float or string array.");
    }
    return v;
}

Value clear(Args& a)
{
    a.count(1, 1);
    Value v = a.value(0);
    if (!isArray(v.type()))
        throw CommandError("clear: the argument must be an array.");
    store(v, defaultValue(v.type()));
    return Value(1);
}
} // namespace arrayimpl

void addArrayBuiltins(std::unordered_map<std::string, BuiltinDef>& table)
{
    using namespace arrayimpl;
    static constexpr BuiltinDef defs[] = {
        {"stringArrayContains", contains<std::string>},
        {"stringArrayFind", indexOf<std::string>},
        {"stringArrayCount", countOf<std::string>},
        {"stringArrayRemove", remove<std::string>},
        {"stringArrayRemoveExact", removeExact},
        {"stringArrayRemoveAtIndex", removeAt<std::string>},
        {"stringArrayInsertAtIndex", insertAt<std::string>},
        {"stringArrayRemoveDuplicates", unique<std::string>},
        {"stringArrayCatenate", catenate<std::string>},
        {"stringArrayToString", join<std::string>},
        {"stringArrayAddPrefix", addPrefix},
        {"stringArrayRemovePrefix", removePrefix},
        {"stringAddPrefix", stringAddPrefix},
        {"appendStringArray", append},
        {"AppendStringArray", append},
        {"floatArrayContains", contains<double>},
        {"floatArrayFind", indexOf<double>},
        {"floatArrayCount", countOf<double>},
        {"floatArrayRemove", remove<double>},
        {"floatArrayRemoveAtIndex", removeAt<double>},
        {"floatArrayInsertAtIndex", insertAt<double>},
        {"floatArrayRemoveDuplicates", unique<double>},
        {"floatArrayCatenate", catenate<double>},
        {"floatArrayToString", join<double>},
        {"intArrayContains", contains<int32_t>},
        {"intArrayFind", indexOf<int32_t>},
        {"intArrayCount", countOf<int32_t>},
        {"intArrayRemove", remove<int32_t>},
        {"intArrayRemoveAtIndex", removeAt<int32_t>},
        {"intArrayInsertAtIndex", insertAt<int32_t>},
        {"intArrayRemoveDuplicates", unique<int32_t>},
        {"intArrayCatenate", catenate<int32_t>},
        {"intArrayToString", join<int32_t>},
        {"sort", sort},
        {"clear", clear},
    };
    for (const BuiltinDef& d : defs)
        table.emplace(d.name, d);
}
} // namespace lila::mayacompat::mel
