#pragma once

#include "ops/Command.h"

#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace lila::mayacompat::mel
{
/** In the order of Value's alternatives. */
enum class Type : uint8_t
{
    None,
    Int,
    Float,
    String,
    Vector,
    Matrix,
    IntArray,
    FloatArray,
    StringArray,
    VectorArray,
};

struct Vec
{
    double x = 0, y = 0, z = 0;
    double operator[](int i) const { return i == 0 ? x : i == 1 ? y : z; }
    double& operator[](int i) { return i == 0 ? x : i == 1 ? y : z; }
    bool operator==(const Vec&) const = default;
};

double length(const Vec& v);

struct Mat
{
    int rows = 0, cols = 0;
    std::vector<double> m;
    double& at(int r, int c) { return m[size_t(r) * size_t(cols) + size_t(c)]; }
    double at(int r, int c) const { return m[size_t(r) * size_t(cols) + size_t(c)]; }
};

using Matrix = std::shared_ptr<Mat>;
using Ints = std::shared_ptr<std::vector<int32_t>>;
using Floats = std::shared_ptr<std::vector<double>>;
using Strings = std::shared_ptr<std::vector<std::string>>;
using Vecs = std::shared_ptr<std::vector<Vec>>;

/** A MEL value. Arrays and matrices share their storage when copied, which is how procs take them by reference. */
struct Value
{
    std::variant<std::monostate, int32_t, double, std::string, Vec, Matrix, Ints, Floats, Strings, Vecs> v;

    Value() = default;
    Value(int32_t i) : v(i) {}
    Value(bool b) : v(int32_t(b)) {}
    Value(double d) : v(d) {}
    Value(std::string s) : v(std::move(s)) {}
    Value(const char* s) : v(std::string(s)) {}
    Value(const Vec& x) : v(x) {}
    Value(Matrix m) : v(std::move(m)) {}
    Value(Ints a) : v(std::move(a)) {}
    Value(Floats a) : v(std::move(a)) {}
    Value(Strings a) : v(std::move(a)) {}
    Value(Vecs a) : v(std::move(a)) {}
    Value(std::vector<int32_t> a) : v(std::make_shared<std::vector<int32_t>>(std::move(a))) {}
    Value(std::vector<double> a) : v(std::make_shared<std::vector<double>>(std::move(a))) {}
    Value(std::vector<std::string> a) : v(std::make_shared<std::vector<std::string>>(std::move(a))) {}
    Value(std::vector<Vec> a) : v(std::make_shared<std::vector<Vec>>(std::move(a))) {}

    Type type() const { return Type(v.index()); }
    bool none() const { return v.index() == 0; }
    template <class T> const T& as() const { return *std::get_if<T>(&v); }
    template <class T> T& as() { return *std::get_if<T>(&v); }
};

inline bool isArray(Type t)
{
    return t >= Type::IntArray;
}
/** The array type holding elements of a scalar type. */
Type arrayOf(Type scalar);
Type elementOf(Type array);
const char* typeName(Type t);
/** The value a declared variable starts with. */
Value defaultValue(Type t);

/** As MEL prints a float: up to ten significant digits. */
std::string formatFloat(double d);

int32_t toInt(const Value& v);
double toFloat(const Value& v);
std::string toString(const Value& v);
Vec toVec(const Value& v);
bool truth(const Value& v);
Value convert(const Value& v, Type to);
/** print's text: one line per array element. */
std::string printed(const Value& v);

size_t arraySize(const Value& v);
Value element(const Value& array, int index);
/** Grows the array to hold the index. */
void setElement(Value& array, int index, const Value& v);

/** Stores into a variable: an untyped one takes the value's type, a typed one converts. Arrays are copied into place. */
void store(Value& cell, const Value& v);

Value fromJson(const json& j);
json toJson(const Value& v);

enum class Op : uint8_t
{
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Pow,
    Eq,
    Ne,
    Lt,
    Gt,
    Le,
    Ge,
};
Value binary(Op op, const Value& a, const Value& b);
Value negate(const Value& v);
} // namespace lila::mayacompat::mel
