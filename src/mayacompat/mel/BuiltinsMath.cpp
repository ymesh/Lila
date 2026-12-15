#include "mayacompat/mel/Runtime.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <random>

namespace lila::mayacompat::mel
{
namespace mathimpl
{
constexpr double kDegrees = 180.0 / std::numbers::pi;

template <double (*F)(double)> Value unary(Args& a)
{
    a.count(1, 1);
    return F(a.number(0));
}

double trunc1(double d) { return std::trunc(d); }
double sind(double d) { return std::sin(d / kDegrees); }
double cosd(double d) { return std::cos(d / kDegrees); }
double tand(double d) { return std::tan(d / kDegrees); }
double asind(double d) { return std::asin(d) * kDegrees; }
double acosd(double d) { return std::acos(d) * kDegrees; }
double atand(double d) { return std::atan(d) * kDegrees; }
double toDegrees(double d) { return d * kDegrees; }
double toRadians(double d) { return d / kDegrees; }
double sin1(double d) { return std::sin(d); }
double cos1(double d) { return std::cos(d); }
double tan1(double d) { return std::tan(d); }
double asin1(double d) { return std::asin(d); }
double acos1(double d) { return std::acos(d); }
double atan1(double d) { return std::atan(d); }
double floor1(double d) { return std::floor(d); }
double ceil1(double d) { return std::ceil(d); }
double exp1(double d) { return std::exp(d); }

double checkedLog(double d)
{
    if (d <= 0)
        throw CommandError("log: the argument must be greater than zero.");
    return std::log(d);
}
double checkedLog10(double d)
{
    if (d <= 0)
        throw CommandError("log10: the argument must be greater than zero.");
    return std::log10(d);
}
double checkedSqrt(double d)
{
    if (d < 0)
        throw CommandError("sqrt: the argument must not be negative.");
    return std::sqrt(d);
}

Value absolute(Args& a)
{
    a.count(1, 1);
    const Value v = a.value(0);
    if (v.type() == Type::Vector)
    {
        const Vec& x = v.as<Vec>();
        return Vec{std::abs(x.x), std::abs(x.y), std::abs(x.z)};
    }
    if (v.type() == Type::Int)
        return int32_t(std::abs(int64_t(v.as<int32_t>())));
    return std::abs(toFloat(v));
}

Value sign(Args& a)
{
    a.count(1, 1);
    const double d = a.number(0);
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

template <bool Larger> Value extreme(Args& a)
{
    a.count(2, 2);
    const Value x = a.value(0), y = a.value(1);
    if (x.type() == Type::Int && y.type() == Type::Int)
        return Larger ? std::max(x.as<int32_t>(), y.as<int32_t>()) : std::min(x.as<int32_t>(), y.as<int32_t>());
    return Larger ? std::max(toFloat(x), toFloat(y)) : std::min(toFloat(x), toFloat(y));
}

Value clamp(Args& a)
{
    a.count(3, 3);
    const double lo = std::min(a.number(0), a.number(1)), hi = std::max(a.number(0), a.number(1));
    const double d = std::clamp(a.number(2), lo, hi);
    if (a.value(0).type() == Type::Int && a.value(1).type() == Type::Int && a.value(2).type() == Type::Int)
        return int32_t(d);
    return d;
}

Value power(Args& a)
{
    a.count(2, 2);
    return std::pow(a.number(0), a.number(1));
}

Value modulo(Args& a)
{
    a.count(2, 2);
    if (a.number(1) == 0)
        throw CommandError("fmod: the divisor must not be zero.");
    return std::fmod(a.number(0), a.number(1));
}

Value hypotenuse(Args& a)
{
    a.count(2, 2);
    return std::hypot(a.number(0), a.number(1));
}

Value arcTangent2(Args& a)
{
    a.count(2, 2);
    return std::atan2(a.number(0), a.number(1));
}
Value arcTangent2Degrees(Args& a)
{
    a.count(2, 2);
    return std::atan2(a.number(0), a.number(1)) * kDegrees;
}

double step(double lo, double hi, double d)
{
    return hi == lo ? (d < lo ? 0.0 : 1.0) : std::clamp((d - lo) / (hi - lo), 0.0, 1.0);
}
Value linearStep(Args& a)
{
    a.count(3, 3);
    return step(a.number(0), a.number(1), a.number(2));
}
Value smoothStep(Args& a)
{
    a.count(3, 3);
    const double t = step(a.number(0), a.number(1), a.number(2));
    return t * t * (3 - 2 * t);
}

std::mt19937& generator()
{
    static std::mt19937 g{std::random_device{}()};
    return g;
}
double uniform(double lo, double hi)
{
    return lo + (hi - lo) * std::generate_canonical<double, 53>(generator());
}

Value seed(Args& a)
{
    a.count(1, 1);
    const int32_t s = a.integer(0);
    generator().seed(uint32_t(s));
    return s;
}

/** rand([min,] max), for floats or, when either is one, vectors. */
Value random(Args& a)
{
    a.count(1, 2);
    const bool two = a.size() == 2;
    if (a.value(0).type() == Type::Vector || a.value(a.size() - 1).type() == Type::Vector)
    {
        const Vec lo = two ? a.vec(0) : Vec{}, hi = a.vec(a.size() - 1);
        return Vec{uniform(lo.x, hi.x), uniform(lo.y, hi.y), uniform(lo.z, hi.z)};
    }
    return uniform(two ? a.number(0) : 0.0, a.number(a.size() - 1));
}

double normal()
{
    return std::normal_distribution<double>{}(generator());
}

/** gauss(sd[, mean]) */
Value gauss(Args& a)
{
    a.count(1, 2);
    if (a.value(0).type() == Type::Vector)
    {
        const Vec sd = a.vec(0), mean = a.size() > 1 ? a.vec(1) : Vec{};
        return Vec{mean.x + sd.x * normal(), mean.y + sd.y * normal(), mean.z + sd.z * normal()};
    }
    return (a.size() > 1 ? a.number(1) : 0.0) + a.number(0) * normal();
}

/** A random point in a sphere or ellipsoid. */
Value sphereRandom(Args& a)
{
    a.count(1, 1);
    const Vec r = a.vec(0);
    for (;;)
    {
        const Vec p{uniform(-1, 1), uniform(-1, 1), uniform(-1, 1)};
        if (length(p) <= 1)
            return Vec{p.x * r.x, p.y * r.y, p.z * r.z};
    }
}

double dot3(const Vec& a, const Vec& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec cross3(const Vec& a, const Vec& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec unit3(const Vec& v)
{
    const double l = length(v);
    return l > 0 ? Vec{v.x / l, v.y / l, v.z / l} : Vec{};
}

Value magnitude(Args& a)
{
    a.count(1, 1);
    return length(a.vec(0));
}
Value dot(Args& a)
{
    a.count(2, 2);
    return dot3(a.vec(0), a.vec(1));
}
Value cross(Args& a)
{
    a.count(2, 2);
    return cross3(a.vec(0), a.vec(1));
}
Value unit(Args& a)
{
    a.count(1, 1);
    return unit3(a.vec(0));
}

/** rot(v, axis, radians) */
Value rotate(Args& a)
{
    a.count(3, 3);
    const Vec v = a.vec(0), k = unit3(a.vec(1));
    const double c = std::cos(a.number(2)), s = std::sin(a.number(2));
    const Vec x = cross3(k, v);
    const double d = dot3(k, v) * (1 - c);
    return Vec{v.x * c + x.x * s + k.x * d, v.y * c + x.y * s + k.y * d, v.z * c + x.z * s + k.z * d};
}

Value angle(Args& a)
{
    a.count(2, 2);
    const double l = length(a.vec(0)) * length(a.vec(1));
    return l > 0 ? std::acos(std::clamp(dot3(a.vec(0), a.vec(1)) / l, -1.0, 1.0)) : 0.0;
}

/** crossProduct(a, b, normalizeInput, normalizeResult) on float arrays. */
Value crossProduct(Args& a)
{
    a.count(2, 4);
    Vec u = a.vec(0), v = a.vec(1);
    if (a.size() > 2 && truth(a.value(2)))
    {
        u = unit3(u);
        v = unit3(v);
    }
    Vec out = cross3(u, v);
    if (a.size() > 3 && truth(a.value(3)))
        out = unit3(out);
    return std::vector<double>{out.x, out.y, out.z};
}

Value dotProduct(Args& a)
{
    a.count(2, 3);
    if (a.size() > 2 && truth(a.value(2)))
        return dot3(unit3(a.vec(0)), unit3(a.vec(1)));
    return dot3(a.vec(0), a.vec(1));
}

Value hsvToRgb(Args& a)
{
    a.count(1, 1);
    const Vec hsv = a.vec(0);
    const double h = (hsv.x - std::floor(hsv.x)) * 6;
    const int sector = int(h);
    const double f = h - sector, v = hsv.z;
    const double p = v * (1 - hsv.y), q = v * (1 - hsv.y * f), t = v * (1 - hsv.y * (1 - f));
    switch (sector)
    {
    case 0: return Vec{v, t, p};
    case 1: return Vec{q, v, p};
    case 2: return Vec{p, v, t};
    case 3: return Vec{p, q, v};
    case 4: return Vec{t, p, v};
    default: return Vec{v, p, q};
    }
}

Value rgbToHsv(Args& a)
{
    a.count(1, 1);
    const Vec c = a.vec(0);
    const double hi = std::max({c.x, c.y, c.z}), lo = std::min({c.x, c.y, c.z}), d = hi - lo;
    double h = 0;
    if (d > 0)
        h = hi == c.x ? (c.y - c.z) / d : hi == c.y ? 2 + (c.z - c.x) / d : 4 + (c.x - c.y) / d;
    h /= 6;
    return Vec{h < 0 ? h + 1 : h, hi > 0 ? d / hi : 0, hi};
}

Value equivalent(Args& a)
{
    a.count(2, 3);
    return Value(std::abs(a.number(0) - a.number(1)) <= (a.size() > 2 ? a.number(2) : 1e-5));
}
} // namespace mathimpl

void addMathBuiltins(std::unordered_map<std::string, BuiltinDef>& table)
{
    using namespace mathimpl;
    static constexpr BuiltinDef defs[] = {
        {"abs", absolute},
        {"sign", sign},
        {"min", extreme<false>},
        {"max", extreme<true>},
        {"clamp", clamp},
        {"pow", power},
        {"fmod", modulo},
        {"hypot", hypotenuse},
        {"sqrt", unary<checkedSqrt>},
        {"exp", unary<exp1>},
        {"log", unary<checkedLog>},
        {"log10", unary<checkedLog10>},
        {"floor", unary<floor1>},
        {"ceil", unary<ceil1>},
        {"trunc", unary<trunc1>},
        {"sin", unary<sin1>},
        {"cos", unary<cos1>},
        {"tan", unary<tan1>},
        {"asin", unary<asin1>},
        {"acos", unary<acos1>},
        {"atan", unary<atan1>},
        {"atan2", arcTangent2},
        {"sind", unary<sind>},
        {"cosd", unary<cosd>},
        {"tand", unary<tand>},
        {"asind", unary<asind>},
        {"acosd", unary<acosd>},
        {"atand", unary<atand>},
        {"atan2d", arcTangent2Degrees},
        {"deg_to_rad", unary<toRadians>},
        {"rad_to_deg", unary<toDegrees>},
        {"linstep", linearStep},
        {"smoothstep", smoothStep},
        {"rand", random},
        {"seed", seed},
        {"gauss", gauss},
        {"sphrand", sphereRandom},
        {"mag", magnitude},
        {"dot", dot},
        {"cross", cross},
        {"unit", unit},
        {"rot", rotate},
        {"angle", angle},
        {"crossProduct", crossProduct},
        {"dotProduct", dotProduct},
        {"hsv_to_rgb", hsvToRgb},
        {"rgb_to_hsv", rgbToHsv},
        {"equivalent", equivalent},
        {"equivalentTol", equivalent},
    };
    for (const BuiltinDef& d : defs)
        table.emplace(d.name, d);
}
} // namespace lila::mayacompat::mel
