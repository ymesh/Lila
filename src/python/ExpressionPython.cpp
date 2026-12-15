#include "python/Python.h"

#include "core/Profile.h"
#include "math/Matrix.h"
#include "math/Vector.h"
#include "rigmath/PythonExpression.h"

#include <nanobind/nanobind.h>
#include <nanobind/stl/string.h>

#include <algorithm>
#include <format>
#include <string>
#include <unordered_map>

namespace nb = nanobind;

namespace lila::python
{
namespace
{
namespace px = scene::pyexpr;

constexpr const char* kMathTypes[] = {"Vector", "Vector2", "Vector4", "Matrix", "Quat", "Rotator", "Transform"};

/** Compiled code by source. An expression's value becomes output; anything else runs as statements. */
struct Compiled
{
    nb::object code;
    bool expression = false;
};

struct Cache
{
    std::unordered_map<std::string, Compiled> code;
    /** builtins, math's names, lila.math's types, pickle: copied for each run. */
    nb::dict base;
    nb::object dumps, loads;
};

Cache*& cacheSlot()
{
    static Cache* c = nullptr;
    return c;
}

Cache& cache()
{
    Cache*& c = cacheSlot();
    if (!c)
    {
        c = new Cache;
        c->base["__builtins__"] = nb::borrow(PyEval_GetBuiltins());
        c->base.update(nb::module_::import_("math").attr("__dict__"));
        nb::module_ lm = nb::module_::import_("_lila").attr("math");
        for (const char* name : kMathTypes)
            c->base[name] = lm.attr(name);
        nb::module_ pickle = nb::module_::import_("pickle");
        c->dumps = pickle.attr("dumps");
        c->loads = pickle.attr("loads");
    }
    return *c;
}

const Compiled& compiled(const std::string& source)
{
    Cache& c = cache();
    if (auto it = c.code.find(source); it != c.code.end())
        return it->second;
    if (c.code.size() >= 1024)
        c.code.clear();
    Compiled out;
    if (PyObject* code = Py_CompileString(source.c_str(), "<pythonExpression>", Py_eval_input))
    {
        out.code = nb::steal(code);
        out.expression = true;
    }
    else
    {
        PyErr_Clear();
        PyObject* statements = Py_CompileString(source.c_str(), "<pythonExpression>", Py_file_input);
        if (!statements)
            throw nb::python_error();
        out.code = nb::steal(statements);
    }
    return c.code.emplace(source, std::move(out)).first->second;
}

nb::object toPython(const scene::PlugValue& v)
{
    return std::visit(
        [](const auto& x) -> nb::object {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, bool>)
                return nb::bool_(x);
            else if constexpr (std::is_same_v<T, int64_t>)
                return nb::int_(x);
            else if constexpr (std::is_same_v<T, double>)
                return nb::float_(x);
            else if constexpr (std::is_same_v<T, std::string>)
                return nb::str(x.c_str(), x.size());
            else if constexpr (std::is_same_v<T, glm::dvec3>)
                return nb::cast(math::Vector(x));
            else if constexpr (std::is_same_v<T, glm::dmat4>)
                return nb::cast(math::Matrix(x));
            else
                return nb::none();
        },
        v);
}

double number(nb::handle h)
{
    const double d = PyFloat_AsDouble(h.ptr());
    if (d == -1.0 && PyErr_Occurred())
        throw nb::python_error();
    return d;
}

/** The plug value of what the code left in an output, or a TypeError naming what it needed. */
scene::PlugValue fromPython(nb::handle h, const px::Port& port)
{
    using scene::PlugType;
    auto wrong = [&](const char* want) {
        return nb::type_error(std::format("{} needs {}, got {}", port.name, want, nb::type_name(h.type()).c_str()).c_str());
    };
    switch (port.type)
    {
    case PlugType::Bool: return PyObject_IsTrue(h.ptr()) == 1;
    case PlugType::Int:
    case PlugType::Enum:
    {
        if (PyFloat_Check(h.ptr()))
            return int64_t(std::llround(PyFloat_AsDouble(h.ptr())));
        const long long i = PyLong_AsLongLong(h.ptr());
        if (i == -1 && PyErr_Occurred())
        {
            PyErr_Clear();
            throw wrong("an int");
        }
        return int64_t(i);
    }
    case PlugType::Float:
    {
        const double d = PyFloat_AsDouble(h.ptr());
        if (d == -1.0 && PyErr_Occurred())
        {
            PyErr_Clear();
            throw wrong("a number");
        }
        return d;
    }
    case PlugType::String:
        if (!nb::isinstance<nb::str>(h))
            throw wrong("a str");
        return nb::cast<std::string>(h);
    case PlugType::Vec3:
    {
        math::Vector v;
        if (nb::try_cast(h, v))
            return v.toGlm();
        if (PySequence_Check(h.ptr()) && PySequence_Size(h.ptr()) == 3)
            return glm::dvec3(number(h[0]), number(h[1]), number(h[2]));
        PyErr_Clear();
        throw wrong("a Vector or 3 numbers");
    }
    case PlugType::Matrix:
    {
        math::Matrix m;
        if (nb::try_cast(h, m))
            return m.toGlm();
        if (PySequence_Check(h.ptr()))
        {
            const Py_ssize_t n = PySequence_Size(h.ptr());
            glm::dmat4 out(1.0);
            if (n == 16)
            {
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 4; ++c)
                        out[r][c] = number(h[size_t(r * 4 + c)]);
                return out;
            }
            if (n == 4)
            {
                for (int r = 0; r < 4; ++r)
                {
                    nb::object row = h[size_t(r)];
                    if (!PySequence_Check(row.ptr()) || PySequence_Size(row.ptr()) != 4)
                        throw wrong("a Matrix, 4 rows of 4 numbers or 16 numbers");
                    for (int c = 0; c < 4; ++c)
                        out[r][c] = number(row[size_t(c)]);
                }
                return out;
            }
        }
        PyErr_Clear();
        throw wrong("a Matrix, 4 rows of 4 numbers or 16 numbers");
    }
    default: throw wrong("a supported value");
    }
}

/** One line for the node's error: the exception's type and message, with the line of the code it came from. */
std::string describe(nb::python_error& e)
{
    const std::string type = nb::cast<std::string>(e.type().attr("__name__"));
    if (e.matches(PyExc_SyntaxError))
        if (nb::object line = e.value().attr("lineno"), text = e.value().attr("msg"); !line.is_none())
            return std::format("line {}: {}: {}", nb::cast<int>(line), type, nb::cast<std::string>(nb::str(text)));
    const std::string message = type + ": " + nb::cast<std::string>(nb::str(e.value()));
    for (nb::handle tb = e.traceback(); tb && !tb.is_none(); tb = tb.attr("tb_next"))
        if (nb::cast<std::string>(tb.attr("tb_frame").attr("f_code").attr("co_filename")) == "<pythonExpression>")
            return std::format("line {}: {}", nb::cast<int>(tb.attr("tb_lineno")), message);
    return message;
}

void evaluate(const px::Call& call, px::Result& result)
{
    LILA_ZONE();
    if (!initialized())
    {
        result.error = "Python isn't running";
        return;
    }
    Gil gil;
    try
    {
        const Compiled& code = compiled(call.code);
        Cache& c = cache();
        nb::dict ns = nb::steal<nb::dict>(PyDict_Copy(c.base.ptr()));
        ns["time"] = call.time;
        ns["frame"] = call.frame;
        for (const auto& [name, value] : call.inputs)
            ns[name.c_str()] = toPython(value);
        if (call.stateful)
        {
            ns["first"] = call.first;
            ns["dt"] = call.dt;
            ns["state"] = call.state.empty() ? nb::object(nb::dict()) : c.loads(nb::bytes(call.state.data(), call.state.size()));
        }
        PyObject* value = PyEval_EvalCode(code.code.ptr(), ns.ptr(), ns.ptr());
        if (!value)
            throw nb::python_error();
        nb::object returned = nb::steal(value);
        if (code.expression)
            ns["output"] = returned;
        result.outputs.resize(call.outputs.size());
        for (size_t i = 0; i < call.outputs.size(); ++i)
            if (PyObject* v = PyDict_GetItemString(ns.ptr(), call.outputs[i].name.c_str()); v && v != Py_None)
                result.outputs[i] = fromPython(nb::handle(v), call.outputs[i]);
        if (call.stateful)
        {
            nb::object state = ns["state"];
            if (!nb::isinstance<nb::dict>(state))
                throw nb::type_error("state must stay a dict");
            try
            {
                nb::bytes b = nb::borrow<nb::bytes>(c.dumps(state, 5));
                result.state.assign(b.c_str(), b.size());
            }
            catch (nb::python_error& e)
            {
                result.error = "state holds something pickle can't store: " + describe(e);
            }
        }
    }
    catch (nb::python_error& e)
    {
        result.error = describe(e);
    }
    catch (const nb::builtin_exception& e)
    {
        result.error = e.what();
    }
    catch (const std::exception& e)
    {
        result.error = e.what();
    }
}
} // namespace

std::vector<ScopeName> expressionScope()
{
    std::vector<ScopeName> out;
    if (!initialized())
        return out;
    Gil gil;
    // Completing a type's members looks it up as lila.math.<type>, which needs the submodule loaded.
    if (PyObject* m = PyImport_ImportModule("lila.math"))
        Py_DECREF(m);
    else
        PyErr_Clear();
    auto add = [&](nb::dict names) {
        for (auto [key, value] : names)
        {
            std::string name = nb::cast<std::string>(key);
            if (name.starts_with('_'))
                continue;
            const bool type = std::ranges::find(kMathTypes, name) != std::end(kMathTypes);
            out.push_back({std::move(name), type, PyCallable_Check(value.ptr()) != 0});
        }
    };
    add(cache().base);
    add(nb::borrow<nb::dict>(PyEval_GetBuiltins()));
    return out;
}

void installExpressionEvaluator() { px::setEvaluator(&evaluate); }

void removeExpressionEvaluator()
{
    px::setEvaluator({});
    Gil gil;
    delete cacheSlot();
    cacheSlot() = nullptr;
}
} // namespace lila::python
