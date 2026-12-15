#include "ui/editor/FlagText.h"

#include "ops/Command.h"

#include <QStringList>

#include <algorithm>

namespace lila::ui::flagText
{
namespace
{
QString number(double v)
{
    return QString::number(v, 'g', 6);
}

QString pythonValue(const json& v)
{
    if (v.is_boolean())
        return v.get<bool>() ? "True" : "False";
    if (v.is_number_integer())
        return QString::number(v.get<long long>());
    if (v.is_number())
        return number(v.get<double>());
    if (v.is_array() && v.size() <= 4 && std::all_of(v.begin(), v.end(), [](const json& x) { return x.is_number(); }))
    {
        QStringList parts;
        for (const json& x : v)
            parts << pythonValue(x);
        return "(" + parts.join(", ") + ")";
    }
    return {};
}
} // namespace

QString spec(const FlagDef& f)
{
    QString out;
    switch (f.type)
    {
    case ArgType::Bool: out = "bool"; break;
    case ArgType::Int: out = "int"; break;
    case ArgType::Float: out = "float"; break;
    case ArgType::String: out = f.choices.empty() ? "str" : "enum"; break;
    case ArgType::Vec3: out = "vec3"; break;
    case ArgType::List: out = "list"; break;
    case ArgType::Any: return {};
    }
    if (f.min && f.max)
        out += " " + number(*f.min) + QChar(0x2013) + number(*f.max);
    else if (f.min)
        out += QString(" ") + QChar(0x2265) + " " + number(*f.min);
    else if (f.max)
        out += QString(" ") + QChar(0x2264) + " " + number(*f.max);
    // Text defaults (paths, choices) stay in the doc: they are long and the choices already list them.
    if (f.type != ArgType::String && !f.defaultValue.is_null())
        if (const QString v = pythonValue(f.defaultValue); !v.isEmpty())
            out += " = " + v;
    return out;
}

QString summary(const FlagDef& f)
{
    if (f.choices.empty())
        return firstSentence(QString::fromStdString(f.doc));
    QStringList choices;
    for (const std::string& c : f.choices)
        choices << QString::fromStdString(c);
    return choices.join(QString(" ") + QChar(0x00B7) + " ");
}

QString firstSentence(const QString& doc)
{
    QString s = doc.simplified();
    if (qsizetype end = s.indexOf(". "); end > 0)
        s.truncate(end + 1);
    return s;
}
} // namespace lila::ui::flagText
