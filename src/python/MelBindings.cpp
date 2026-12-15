#include "core/Paths.h"
#include "mayacompat/MayaCompat.h"
#include "mayacompat/mel/Mel.h"
#include "python/Convert.h"
#include "python/Python.h"

#include <nanobind/nanobind.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>

namespace nb = nanobind;
using lila::json;

namespace lila::python
{
namespace melbindings
{
namespace mel = mayacompat::mel;

/** toPy, with a vector as a tuple. */
nb::object toPython(const json& j)
{
    if (j.is_object() && j.contains("__tuple__"))
        return nb::tuple(toPy(j["__tuple__"]));
    if (!j.is_array())
        return toPy(j);
    nb::list l;
    for (const json& x : j)
        l.append(toPython(x));
    return l;
}

/** python(): the value of one expression, or nothing for statements. */
json runSource(const std::string& source)
{
    Gil gil;
    try
    {
        nb::module_ builtins = nb::module_::import_("builtins");
        nb::object scope = nb::module_::import_("__main__").attr("__dict__");
        nb::object code;
        try
        {
            code = builtins.attr("compile")(source, "<MEL python>", "eval");
        }
        catch (nb::python_error& e)
        {
            if (!e.matches(PyExc_SyntaxError))
                throw;
        }
        if (code.is_valid())
            return toJson(builtins.attr("eval")(code, scope));
        builtins.attr("exec")(builtins.attr("compile")(source, "<MEL python>", "exec"), scope);
        return nullptr;
    }
    catch (nb::python_error& e)
    {
        const std::string message = nb::cast<std::string>(nb::str(e.value()));
        // An Unsupported stays one on its way back through MEL, and its name was counted when it was raised.
        if (e.matches(nb::module_::import_("_lila").attr("maya").attr("Unsupported")))
            throw mayacompat::Unsupported(message.substr(0, message.find(" is not supported by ")));
        throw CommandError(message.empty() ? nb::cast<std::string>(e.type().attr("__name__")) : message);
    }
}

/** A task as a Python callable, which an idle queue holds and calls. */
nb::object callback(std::function<void()> task)
{
    return nb::cpp_function([task = std::move(task)] { task(); });
}
} // namespace melbindings

/** The MEL interpreter, on _lila.maya. */
void bindMel(nb::module_& r)
{
    using namespace melbindings;
    mel::setPythonHook(runSource);

    r.def(
        "mel_eval", [](const std::string& source, const std::string& filename) { return toPython(mel::eval(source, filename)); }, nb::arg("source"),
        nb::arg("filename") = "");
    r.def(
        "mel_eval_typed",
        [](const std::string& source) {
            std::string type;
            nb::object value = toPython(mel::evalTyped(source, type));
            return nb::make_tuple(value, type);
        },
        nb::arg("source"), "Runs MEL and gives (value, its MEL type).");
    r.def("mel_source", [](const std::string& path) { return toPython(mel::sourceFile(paths::fromUtf8(path))); }, nb::arg("path"));
    r.def(
        "mel_parse", [](const std::string& source, const std::string& filename) { return toPython(mel::dump(source, filename)); }, nb::arg("source"),
        nb::arg("filename") = "");
    r.def("mel_global", [](const std::string& name) { return toPython(mel::global(name)); }, nb::arg("name"));
    r.def("mel_set_global", [](const std::string& name, nb::handle value) { mel::setGlobal(name, toJson(value)); }, nb::arg("name"), nb::arg("value"));
    r.def("mel_callable", &mel::callable, nb::arg("name"));
    r.def("mel_builtins", &mel::builtins);
    r.def("mel_running", &mel::running);
    r.def(
        "mel_set_defer",
        [](nb::callable fn) {
            mel::setDeferHook([held = hold(fn)](std::function<void()> task) {
                Gil gil;
                nb::borrow<nb::object>(held.get())(callback(std::move(task)));
            });
        },
        nb::arg("fn"), "Gives deferred MEL to fn(callable), which calls it when Lila is idle.");
}
} // namespace lila::python
