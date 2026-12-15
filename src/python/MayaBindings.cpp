#include "mayacompat/MayaCompat.h"
#include "scene/Graph.h"
#include "python/Convert.h"
#include "python/Python.h"

#include <nanobind/nanobind.h>
#include <nanobind/stl/string.h>

namespace nb = nanobind;
using lila::json;

namespace lila::python
{
namespace
{
/** toPy, with {"__tuple__": [...]} as a tuple. */
nb::object mayaPy(const json& j)
{
    if (j.is_array())
    {
        nb::list l;
        for (const json& x : j)
            l.append(mayaPy(x));
        return l;
    }
    if (j.is_object() && j.contains("__tuple__"))
        return nb::tuple(mayaPy(j["__tuple__"]));
    if (j.is_object())
    {
        nb::dict d;
        for (const auto& [k, v] : j.items())
            d[k.c_str()] = mayaPy(v);
        return d;
    }
    return toPy(j);
}

nb::dict counts(const std::map<std::string, int>& log)
{
    nb::dict d;
    for (const auto& [k, n] : log)
        d[k.c_str()] = n;
    return d;
}

mayacompat::FlagType flagType(const std::string& t)
{
    using T = mayacompat::FlagType;
    static const std::map<std::string, T> types = {{"bool", T::Bool},   {"int", T::Int},     {"float", T::Float}, {"string", T::String},
                                                   {"vec3", T::Vec3},   {"tuple", T::Tuple}, {"range", T::Range}, {"list", T::List},
                                                   {"any", T::Any},     {"script", T::Script}};
    auto it = types.find(t);
    if (it == types.end())
        throw nb::value_error(("unknown flag type '" + t + "'").c_str());
    return it->second;
}

/** A Python command as MEL calls it: fn(*objects, **flags), q or e set for the mode. */
json callPython(const std::shared_ptr<PyObject>& fn, const mayacompat::Call& call)
{
    Gil gil;
    nb::list args;
    for (const json& o : call.objects)
        args.append(mayaPy(o));
    nb::dict kwargs;
    for (const auto& [k, v] : call.flags.items())
        kwargs[k.c_str()] = mayaPy(v);
    if (call.mode == mayacompat::Query)
        kwargs["query"] = true;
    if (call.mode == mayacompat::Edit)
        kwargs["edit"] = true;
    try
    {
        return toJson(nb::borrow<nb::object>(fn.get())(*args, **kwargs));
    }
    catch (nb::python_error& e)
    {
        throw CommandError(nb::cast<std::string>(nb::str(e.value())));
    }
}
} // namespace

void bindOm(nb::module_& r);
void bindMel(nb::module_& r);

/** The word register() takes for a flag's type. */
const char* flagWord(mayacompat::FlagType t)
{
    using T = mayacompat::FlagType;
    switch (t)
    {
    case T::Bool: return "bool";
    case T::Int: return "int";
    case T::Float: return "float";
    case T::String: return "string";
    case T::Vec3: return "vec3";
    case T::Tuple: return "tuple";
    case T::Range: return "range";
    case T::List: return "list";
    case T::Any: return "any";
    case T::Script: return "script";
    }
    return "any";
}

/** _lila.maya: the Maya Compatibility command table the maya package wraps. */
void bindMaya(nb::module_& m)
{
    nb::module_ r = m.def_submodule("maya", "Maya Compatibility's command table. Use the maya package instead.");
    mayacompat::registerCommands();

    nb::module_ maya = r;
    static nb::exception<mayacompat::Unsupported> unsupported(maya, "Unsupported", PyExc_RuntimeError);

    r.def("execute", [](const std::string& name, nb::handle args, nb::dict flags) {
        return mayaPy(mayacompat::execute(name, toJson(args), toJson(flags)));
    });
    r.def("has", [](const std::string& name) { return mayacompat::find(name) != nullptr; });
    r.def("edit_version", [] { return lila::scene::Graph::current().editVersion(); });
    r.def("commands", [] {
        nb::dict out;
        for (const mayacompat::Command* c : mayacompat::all())
        {
            nb::list flags;
            for (const mayacompat::Flag& f : c->flags)
                flags.append(nb::make_tuple(f.name, f.shortName, int(f.modes), f.multi, flagWord(f.type), f.count, f.queryValue));
            out[c->name.c_str()] = flags;
        }
        return out;
    });
    r.def("unsupported_log", [] { return counts(mayacompat::unsupportedLog()); });
    r.def("call_log", [] { return counts(mayacompat::callLog()); });
    r.def("clear_logs", [] {
        mayacompat::unsupportedLog().clear();
        mayacompat::callLog().clear();
    });
    r.def("record_time_change", [](double from, double to) { mayacompat::recordTimeChange(from, to); });
    r.def("set_current_namespace", [](const std::string& ns) { mayacompat::setCurrentNamespace(ns); });
    r.def("begin_call", [] { mayacompat::beginCall(); });
    r.def("end_call", [] {
        nb::list out;
        for (const auto& [from, to] : mayacompat::endCall())
            out.append(nb::make_tuple(from, to));
        return out;
    });
    r.def("note_unsupported", [](const std::string& what) { ++mayacompat::unsupportedLog()[what]; });
    r.def(
        "register",
        [](const std::string& name, nb::list flags, nb::callable fn) {
            mayacompat::Command c{.name = name};
            for (nb::handle item : flags)
            {
                nb::tuple t = nb::cast<nb::tuple>(item);
                mayacompat::Flag f;
                f.name = nb::cast<std::string>(t[0]);
                f.shortName = nb::cast<std::string>(t[1]);
                f.type = flagType(nb::cast<std::string>(t[2]));
                f.modes = uint8_t(nb::cast<int>(t[3]));
                f.multi = nb::cast<bool>(t[4]);
                f.count = nb::cast<int>(t[5]);
                f.queryValue = nb::len(t) > 6 && nb::cast<bool>(t[6]);
                c.flags.push_back(std::move(f));
            }
            c.run = [held = hold(fn)](mayacompat::Call& call) { return callPython(held, call); };
            c.undoable = false;
            c.scripted = true;
            mayacompat::registerCommand(std::move(c));
        },
        nb::arg("name"), nb::arg("flags"), nb::arg("fn"),
        "Adds a command written in Python. Each flag: (long, short, type, modes, multi, count[, queryValue]).");
    bindOm(r);
    bindMel(r);
}
} // namespace lila::python
