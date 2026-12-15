#include "mayacompat/mel/Value.h"

#include "mayacompat/mel/Runtime.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <limits>

namespace lila::mayacompat::mel
{
namespace valueimpl
{
constexpr int kMaxIndex = 100'000'000;

[[noreturn]] void cannotConvert(Type from, Type to)
{
    throw CommandError(std::format("Cannot convert data of type {} to type {}.", typeName(from), typeName(to)));
}

int32_t narrow(double d)
{
    if (!(d > -2147483649.0))
        return std::isnan(d) ? 0 : std::numeric_limits<int32_t>::min();
    return d < 2147483648.0 ? int32_t(d) : std::numeric_limits<int32_t>::max();
}

enum class Number : uint8_t
{
    Int,
    Float,
};

/** Maya warns when a string does not read as a whole number, and takes the part that does. */
double parse(const std::string& s, Number kind)
{
    const char* begin = s.c_str();
    char* end = nullptr;
    const double d = std::strtod(begin, &end);
    const char* rest = end;
    while (*rest == ' ' || *rest == '\t' || *rest == '\n' || *rest == '\r')
        ++rest;
    if (end == begin || *rest)
        warn(kind == Number::Int ? std::format("Converting string \"{}\" to an int value of {}.", s, narrow(d))
                                 : std::format("Converting string \"{}\" to a float value of {}.", s, formatFloat(d)));
    return d;
}

/** The only element of an array of one, else nothing: commands differ in whether they return a value or a list of it. */
Value lone(const Value& v)
{
    if (isArray(v.type()) && arraySize(v) == 1)
        return element(v, 0);
    return {};
}

double scalar(const Value& v, Number kind)
{
    switch (v.type())
    {
    case Type::None: return 0;
    case Type::Int: return v.as<int32_t>();
    case Type::Float: return v.as<double>();
    case Type::String: return v.as<std::string>().empty() ? 0.0 : parse(v.as<std::string>(), kind);
    case Type::Vector: return length(v.as<Vec>());
    default: break;
    }
    if (Value one = lone(v); !one.none())
        return scalar(one, kind);
    cannotConvert(v.type(), kind == Number::Int ? Type::Int : Type::Float);
}

template <class T, class F> std::vector<T> elements(const Value& v, F get)
{
    std::vector<T> out;
    if (v.none())
        return out;
    if (!isArray(v.type()))
    {
        out.push_back(get(v));
        return out;
    }
    const size_t n = arraySize(v);
    out.reserve(n);
    for (size_t i = 0; i < n; ++i)
        out.push_back(get(element(v, int(i))));
    return out;
}

bool numeric(const Value& v)
{
    return v.type() == Type::Int || v.type() == Type::Float;
}

/** The number an operand counts as. */
Value number(const Value& v)
{
    if (v.none())
        return Value(0);
    if (Value one = lone(v); !one.none())
        return number(one);
    if (v.type() != Type::String)
        return v;
    const double d = scalar(v, Number::Float);
    return d == std::floor(d) && std::abs(d) < 2e9 && v.as<std::string>().find('.') == std::string::npos ? Value(int32_t(d)) : Value(d);
}

Mat matrixOf(const Value& v, const Mat& like)
{
    if (v.type() == Type::Matrix)
        return *v.as<Matrix>();
    return Mat{like.rows, like.cols, std::vector<double>(like.m.size(), toFloat(v))};
}

Value matrixOp(Op op, const Value& a, const Value& b)
{
    if (op == Op::Mul && a.type() == Type::Matrix && b.type() == Type::Matrix)
    {
        const Mat& l = *a.as<Matrix>();
        const Mat& r = *b.as<Matrix>();
        if (l.cols != r.rows)
            throw CommandError("Matrix sizes do not match.");
        auto out = std::make_shared<Mat>(Mat{l.rows, r.cols, std::vector<double>(size_t(l.rows) * size_t(r.cols))});
        for (int i = 0; i < l.rows; ++i)
            for (int j = 0; j < r.cols; ++j)
                for (int k = 0; k < l.cols; ++k)
                    out->at(i, j) += l.at(i, k) * r.at(k, j);
        return out;
    }
    const Mat& shape = a.type() == Type::Matrix ? *a.as<Matrix>() : *b.as<Matrix>();
    const Mat l = matrixOf(a, shape), r = matrixOf(b, shape);
    if (l.rows != r.rows || l.cols != r.cols)
        throw CommandError("Matrix sizes do not match.");
    if (op == Op::Eq || op == Op::Ne)
        return Value((l.m == r.m) == (op == Op::Eq));
    auto out = std::make_shared<Mat>(l);
    for (size_t i = 0; i < l.m.size(); ++i)
        out->m[i] = toFloat(binary(op, Value(l.m[i]), Value(r.m[i])));
    return out;
}

Value vectorOp(Op op, const Value& va, const Value& vb)
{
    const Vec a = toVec(va), b = toVec(vb);
    const bool both = va.type() == Type::Vector && vb.type() == Type::Vector;
    switch (op)
    {
    case Op::Add: return Vec{a.x + b.x, a.y + b.y, a.z + b.z};
    case Op::Sub: return Vec{a.x - b.x, a.y - b.y, a.z - b.z};
    case Op::Mul:
        if (both)
            return a.x * b.x + a.y * b.y + a.z * b.z;
        return Vec{a.x * b.x, a.y * b.y, a.z * b.z};
    case Op::Div:
        if (b.x == 0 || b.y == 0 || b.z == 0)
            throw CommandError("Division by zero.");
        return Vec{a.x / b.x, a.y / b.y, a.z / b.z};
    case Op::Pow: return Vec{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    case Op::Mod:
        if (b.x == 0 || b.y == 0 || b.z == 0)
            throw CommandError("Modulus by zero.");
        return Vec{std::fmod(a.x, b.x), std::fmod(a.y, b.y), std::fmod(a.z, b.z)};
    case Op::Eq: return Value(a == b);
    case Op::Ne: return Value(!(a == b));
    case Op::Lt: return Value(length(a) < length(b));
    case Op::Gt: return Value(length(a) > length(b));
    case Op::Le: return Value(length(a) <= length(b));
    case Op::Ge: return Value(length(a) >= length(b));
    }
    return {};
}

template <class T> Value compare(Op op, const T& a, const T& b)
{
    switch (op)
    {
    case Op::Eq: return Value(a == b);
    case Op::Ne: return Value(a != b);
    case Op::Lt: return Value(a < b);
    case Op::Gt: return Value(a > b);
    case Op::Le: return Value(a <= b);
    default: return Value(a >= b);
    }
}

/** MEL ints wrap. */
Value wrapped(int64_t i)
{
    return Value(int32_t(uint32_t(uint64_t(i))));
}

Value intOp(Op op, int32_t a, int32_t b)
{
    switch (op)
    {
    case Op::Add: return wrapped(int64_t(a) + b);
    case Op::Sub: return wrapped(int64_t(a) - b);
    case Op::Mul: return wrapped(int64_t(a) * b);
    case Op::Div:
        if (b == 0)
            throw CommandError("Division by zero.");
        return wrapped(int64_t(a) / b);
    case Op::Mod:
        if (b == 0)
            throw CommandError("Modulus by zero.");
        return wrapped(int64_t(a) % b);
    case Op::Pow: return std::pow(double(a), double(b));
    default: return compare(op, a, b);
    }
}

Value floatOp(Op op, double a, double b)
{
    switch (op)
    {
    case Op::Add: return a + b;
    case Op::Sub: return a - b;
    case Op::Mul: return a * b;
    case Op::Div:
        if (b == 0)
            throw CommandError("Division by zero.");
        return a / b;
    case Op::Mod:
        if (b == 0)
            throw CommandError("Modulus by zero.");
        return std::fmod(a, b);
    case Op::Pow: return std::pow(a, b);
    default: return compare(op, a, b);
    }
}

template <class P> concept Shared = requires { typename P::element_type; };

/** The value with storage of its own. A temporary's is already its own. */
Value detached(const Value& x)
{
    return std::visit(
        [&](const auto& p) -> Value {
            using P = std::decay_t<decltype(p)>;
            if constexpr (Shared<P>)
                if (p.use_count() > 1)
                    return Value(std::make_shared<typename P::element_type>(*p));
            return x;
        },
        x.v);
}
} // namespace valueimpl

double length(const Vec& v)
{
    return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
}

Type arrayOf(Type scalar)
{
    switch (scalar)
    {
    case Type::Int: return Type::IntArray;
    case Type::Float: return Type::FloatArray;
    case Type::Vector: return Type::VectorArray;
    default: return Type::StringArray;
    }
}

Type elementOf(Type array)
{
    switch (array)
    {
    case Type::IntArray: return Type::Int;
    case Type::FloatArray: return Type::Float;
    case Type::StringArray: return Type::String;
    case Type::VectorArray: return Type::Vector;
    default: return array;
    }
}

const char* typeName(Type t)
{
    static const char* const names[] = {"none", "int", "float", "string", "vector", "matrix", "int[]", "float[]", "string[]", "vector[]"};
    return names[size_t(t)];
}

Value defaultValue(Type t)
{
    switch (t)
    {
    case Type::None: return {};
    case Type::Int: return Value(0);
    case Type::Float: return Value(0.0);
    case Type::String: return Value(std::string());
    case Type::Vector: return Value(Vec{});
    case Type::Matrix: return Value(std::make_shared<Mat>());
    case Type::IntArray: return Value(std::vector<int32_t>());
    case Type::FloatArray: return Value(std::vector<double>());
    case Type::StringArray: return Value(std::vector<std::string>());
    case Type::VectorArray: return Value(std::vector<Vec>());
    }
    return {};
}

std::string formatFloat(double d)
{
    char buffer[48];
    std::snprintf(buffer, sizeof buffer, "%.10g", d);
    return buffer;
}

int32_t toInt(const Value& v)
{
    return v.type() == Type::Int ? v.as<int32_t>() : valueimpl::narrow(valueimpl::scalar(v, valueimpl::Number::Int));
}

double toFloat(const Value& v)
{
    return v.type() == Type::Float ? v.as<double>() : valueimpl::scalar(v, valueimpl::Number::Float);
}

std::string toString(const Value& v)
{
    switch (v.type())
    {
    case Type::None: return {};
    case Type::Int: return std::to_string(v.as<int32_t>());
    case Type::Float: return formatFloat(v.as<double>());
    case Type::String: return v.as<std::string>();
    case Type::Vector:
    {
        const Vec& x = v.as<Vec>();
        return formatFloat(x.x) + " " + formatFloat(x.y) + " " + formatFloat(x.z);
    }
    default: break;
    }
    if (Value one = valueimpl::lone(v); !one.none())
        return toString(one);
    valueimpl::cannotConvert(v.type(), Type::String);
}

Vec toVec(const Value& v)
{
    switch (v.type())
    {
    case Type::Vector: return v.as<Vec>();
    case Type::FloatArray:
    case Type::IntArray:
    {
        Vec out;
        for (int i = 0; i < 3 && i < int(arraySize(v)); ++i)
            out[i] = toFloat(element(v, i));
        return out;
    }
    case Type::String:
    {
        Vec out;
        const char* p = v.as<std::string>().c_str();
        for (int i = 0; i < 3; ++i)
        {
            char* end = nullptr;
            out[i] = std::strtod(p, &end);
            p = end;
        }
        return out;
    }
    default: break;
    }
    if (Value one = valueimpl::lone(v); !one.none())
        return toVec(one);
    if (v.none() || valueimpl::numeric(v))
    {
        const double d = toFloat(v);
        return {d, d, d};
    }
    valueimpl::cannotConvert(v.type(), Type::Vector);
}

bool truth(const Value& v)
{
    switch (v.type())
    {
    case Type::Int: return v.as<int32_t>() != 0;
    case Type::Float: return v.as<double>() != 0.0;
    case Type::String:
    {
        const std::string& s = v.as<std::string>();
        if (s == "true" || s == "on" || s == "yes")
            return true;
        if (s == "false" || s == "off" || s == "no")
            return false;
        break;
    }
    default: break;
    }
    return toFloat(v) != 0.0;
}

Value convert(const Value& v, Type to)
{
    using namespace valueimpl;
    if (v.type() == to)
        return v;
    switch (to)
    {
    case Type::None: return v;
    case Type::Int: return toInt(v);
    case Type::Float: return toFloat(v);
    case Type::String: return toString(v);
    case Type::Vector: return toVec(v);
    case Type::Matrix:
        if (v.none())
            return defaultValue(to);
        if (v.type() == Type::Vector)
        {
            const Vec& x = v.as<Vec>();
            return std::make_shared<Mat>(Mat{1, 3, {x.x, x.y, x.z}});
        }
        cannotConvert(v.type(), to);
    case Type::IntArray: return elements<int32_t>(v, toInt);
    case Type::FloatArray:
        if (v.type() == Type::Vector)
        {
            const Vec& x = v.as<Vec>();
            return std::vector<double>{x.x, x.y, x.z};
        }
        if (v.type() == Type::Matrix)
            return std::vector<double>(v.as<Matrix>()->m);
        return elements<double>(v, toFloat);
    case Type::StringArray: return elements<std::string>(v, toString);
    case Type::VectorArray: return elements<Vec>(v, toVec);
    }
    return v;
}

std::string printed(const Value& v)
{
    if (isArray(v.type()))
    {
        std::string out;
        for (size_t i = 0; i < arraySize(v); ++i)
            out += toString(element(v, int(i))) + "\n";
        return out;
    }
    if (v.type() == Type::Matrix)
    {
        const Mat& m = *v.as<Matrix>();
        std::string out;
        for (int r = 0; r < m.rows; ++r)
            for (int c = 0; c < m.cols; ++c)
                out += formatFloat(m.at(r, c)) + (c + 1 == m.cols ? "\n" : " ");
        return out;
    }
    return toString(v);
}

size_t arraySize(const Value& v)
{
    switch (v.type())
    {
    case Type::IntArray: return v.as<Ints>()->size();
    case Type::FloatArray: return v.as<Floats>()->size();
    case Type::StringArray: return v.as<Strings>()->size();
    case Type::VectorArray: return v.as<Vecs>()->size();
    default: return 0;
    }
}

Value element(const Value& a, int index)
{
    if (index < 0)
        throw CommandError(std::format("Array index {} is negative.", index));
    const size_t i = size_t(index);
    if (i >= arraySize(a))
        return defaultValue(elementOf(a.type()));
    switch (a.type())
    {
    case Type::IntArray: return (*a.as<Ints>())[i];
    case Type::FloatArray: return (*a.as<Floats>())[i];
    case Type::StringArray: return (*a.as<Strings>())[i];
    case Type::VectorArray: return (*a.as<Vecs>())[i];
    default: return {};
    }
}

void setElement(Value& a, int index, const Value& v)
{
    if (index < 0)
        throw CommandError(std::format("Array index {} is negative.", index));
    if (index > valueimpl::kMaxIndex)
        throw CommandError(std::format("Array index {} is too large.", index));
    const size_t i = size_t(index);
    const auto put = [i](auto& vec, auto item) {
        if (i >= vec.size())
            vec.resize(i + 1);
        vec[i] = std::move(item);
    };
    switch (a.type())
    {
    case Type::IntArray: return put(*a.as<Ints>(), toInt(v));
    case Type::FloatArray: return put(*a.as<Floats>(), toFloat(v));
    case Type::StringArray: return put(*a.as<Strings>(), toString(v));
    case Type::VectorArray: return put(*a.as<Vecs>(), toVec(v));
    default: throw CommandError(std::format("Cannot index a value of type {}.", typeName(a.type())));
    }
}

void store(Value& cell, const Value& v)
{
    if (cell.none())
    {
        cell = v.none() ? defaultValue(Type::StringArray) : valueimpl::detached(v);
        return;
    }
    if (cell.type() != v.type())
        return store(cell, convert(v, cell.type()));
    std::visit(
        [&](auto& p) {
            using P = std::decay_t<decltype(p)>;
            const P& q = *std::get_if<P>(&v.v);
            if constexpr (valueimpl::Shared<P>)
            {
                // Through the shared storage, so a proc's caller sees it.
                if (p != q)
                    *p = *q;
            }
            else
                p = q;
        },
        cell.v);
}

Value fromJson(const json& j)
{
    switch (j.type())
    {
    case json::value_t::boolean: return Value(j.get<bool>());
    case json::value_t::number_integer:
    case json::value_t::number_unsigned:
    {
        const int64_t i = j.get<int64_t>();
        if (i < std::numeric_limits<int32_t>::min() || i > std::numeric_limits<int32_t>::max())
            return double(i);
        return int32_t(i);
    }
    case json::value_t::number_float: return j.get<double>();
    case json::value_t::string: return j.get<std::string>();
    case json::value_t::object:
        if (auto it = j.find("__tuple__"); it != j.end())
            return fromJson(*it);
        return j.dump();
    case json::value_t::array: break;
    default: return {};
    }

    std::vector<Value> flat;
    const auto flatten = [&](const auto& self, const json& a) -> void {
        for (const json& item : a)
            if (item.is_array())
                self(self, item);
            else if (item.is_object() && item.contains("__tuple__"))
                self(self, item["__tuple__"]);
            else
                flat.push_back(fromJson(item));
    };
    flatten(flatten, j);
    Type type = flat.empty() ? Type::String : Type::Int;
    for (const Value& v : flat)
        if (v.type() == Type::Float && type == Type::Int)
            type = Type::Float;
        else if (!valueimpl::numeric(v))
            type = Type::String;
    Value out = defaultValue(arrayOf(type));
    for (size_t i = 0; i < flat.size(); ++i)
        setElement(out, int(i), flat[i]);
    return out;
}

json toJson(const Value& v)
{
    const auto tuple = [](const Vec& x) {
        json t = json::object();
        t["__tuple__"] = json::array({x.x, x.y, x.z});
        return t;
    };
    switch (v.type())
    {
    case Type::None: return nullptr;
    case Type::Int: return v.as<int32_t>();
    case Type::Float: return v.as<double>();
    case Type::String: return v.as<std::string>();
    case Type::Vector: return tuple(v.as<Vec>());
    case Type::Matrix: return json(v.as<Matrix>()->m);
    case Type::IntArray: return json(*v.as<Ints>());
    case Type::FloatArray: return json(*v.as<Floats>());
    case Type::StringArray: return json(*v.as<Strings>());
    case Type::VectorArray: break;
    }
    json out = json::array();
    for (const Vec& x : *v.as<Vecs>())
        out.push_back(tuple(x));
    return out;
}

Value binary(Op op, const Value& a, const Value& b)
{
    using namespace valueimpl;
    if (a.type() == Type::Int && b.type() == Type::Int)
        return intOp(op, a.as<int32_t>(), b.as<int32_t>());
    if (a.type() == Type::Float && b.type() == Type::Float)
        return floatOp(op, a.as<double>(), b.as<double>());
    if (a.type() == Type::String && b.type() == Type::String && op >= Op::Eq)
        return compare(op, a.as<std::string>(), b.as<std::string>());
    if (a.type() == Type::String || b.type() == Type::String)
    {
        if (op == Op::Add)
            return toString(a) + toString(b);
        if (op == Op::Eq || op == Op::Ne)
            return Value((toString(a) == toString(b)) == (op == Op::Eq));
    }
    if (a.type() == Type::Matrix || b.type() == Type::Matrix)
        return matrixOp(op, a, b);
    if (isArray(a.type()) && isArray(b.type()) && (op == Op::Eq || op == Op::Ne))
        return Value((toJson(a) == toJson(b)) == (op == Op::Eq));
    if (a.type() == Type::Vector || b.type() == Type::Vector)
        return vectorOp(op, a, b);
    const Value x = number(a), y = number(b);
    if (x.type() == Type::String || y.type() == Type::String)
        return binary(op, x, y);
    if (x.type() == Type::Int && y.type() == Type::Int)
        return intOp(op, x.as<int32_t>(), y.as<int32_t>());
    return floatOp(op, toFloat(x), toFloat(y));
}

Value negate(const Value& v)
{
    switch (v.type())
    {
    case Type::Int: return int32_t(0u - uint32_t(v.as<int32_t>()));
    case Type::Float: return -v.as<double>();
    case Type::Vector: return Vec{-v.as<Vec>().x, -v.as<Vec>().y, -v.as<Vec>().z};
    default: return binary(Op::Mul, v, Value(-1));
    }
}
} // namespace lila::mayacompat::mel
