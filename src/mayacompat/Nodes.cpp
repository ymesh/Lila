#include "mayacompat/Nodes.h"

#include "curve/CurveNodes.h"
#include "scene/AnimCurve.h"
#include "scene/Transform.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace lila::mayacompat
{
namespace
{
namespace curvenodes
{
using namespace scene;
using curve::Spline;

constexpr uint32_t kIn = AttrInput | AttrStorable | AttrKeyable;

AttrDef scalar(const char* name, const char* shortName, double def, uint32_t flags = kIn)
{
    return {.name = name, .shortName = shortName, .type = PlugType::Float, .defaultValue = def, .flags = flags};
}

AttrDef vec3(const char* name, const char* shortName, uint32_t flags, std::array<std::string, 3> kids, std::array<std::string, 3> shorts,
             glm::dvec3 def = glm::dvec3(0.0))
{
    AttrDef d{.name = name, .shortName = shortName, .type = PlugType::Vec3, .defaultValue = def, .flags = flags};
    d.childNames = std::move(kids);
    d.childShort = std::move(shorts);
    return d;
}

AttrDef curveIn(const char* name, const char* shortName)
{
    return {.name = name, .shortName = shortName, .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrHidden};
}

const Spline* splineAt(const Node& n, int attr)
{
    const curve::Splines& s = curve::splinesOf(n.value(attr));
    return s.empty() || curve::spanCount(s.front()) < 1 ? nullptr : &s.front();
}

/** Distinct knots: where each span starts, and the end of the last. */
std::vector<double> breaks(const Spline& s)
{
    std::vector<double> out;
    const int spans = curve::spanCount(s);
    if (s.kind == curve::Kind::Nurbs && !s.knots.empty())
    {
        const size_t skip = s.closed ? 0 : size_t(s.degree);
        for (size_t i = skip; i + skip < s.knots.size(); ++i)
            if (out.empty() || s.knots[i] > out.back() + 1e-12)
                out.push_back(s.knots[i]);
    }
    if (int(out.size()) != spans + 1)
    {
        out.clear();
        for (int i = 0; i <= spans; ++i)
            out.push_back(double(i));
    }
    return out;
}

/** Maya's curve parameter as the span parameter Lila evaluates at, and how fast it runs. */
std::pair<double, double> toSpan(const std::vector<double>& b, double u)
{
    u = std::clamp(u, b.front(), b.back());
    size_t k = 0;
    while (k + 2 < b.size() && u >= b[k + 1])
        ++k;
    const double width = b[k + 1] - b[k];
    return {double(k) + (u - b[k]) / width, 1.0 / width};
}

double toParameter(const std::vector<double>& b, double span)
{
    const size_t k = std::min(size_t(std::max(span, 0.0)), b.size() - 2);
    return b[k] + (span - double(k)) * (b[k + 1] - b[k]);
}

constexpr int kSteps = 64;

/** Arc length up to each of kSteps samples per span. */
std::vector<double> lengths(const Spline& s)
{
    const int count = curve::spanCount(s) * kSteps;
    std::vector<double> out{0.0};
    glm::dvec3 last = curve::pointAt(s, 0.0);
    for (int i = 1; i <= count; ++i)
    {
        const glm::dvec3 p = curve::pointAt(s, double(i) / kSteps);
        out.push_back(out.back() + glm::length(p - last));
        last = p;
    }
    return out;
}

double spanAtFraction(const Spline& s, double f)
{
    const std::vector<double> l = lengths(s);
    const double want = std::clamp(f, 0.0, 1.0) * l.back();
    const auto it = std::lower_bound(l.begin(), l.end(), want);
    const size_t i = size_t(it - l.begin());
    if (i == 0)
        return 0.0;
    const double step = l[i] - l[i - 1];
    return (double(i - 1) + (step > 0.0 ? (want - l[i - 1]) / step : 0.0)) / kSteps;
}

class CurveInfo : public Node
{
public:
    enum Attr
    {
        kInputCurve,
        kArcLength,
    };
    void compute(const EvalContext&) override
    {
        const Spline* s = splineAt(*this, kInputCurve);
        setOutput(kArcLength, s ? lengths(*s).back() : 0.0);
    }
};

class PointOnCurveInfo : public Node
{
public:
    enum Attr
    {
        kInputCurve,
        kParameter,
        kTop,
        kPosition,
        kNormal,
        kNormalizedNormal,
        kTangent,
        kNormalizedTangent,
        kCurvatureRadius,
    };
    void compute(const EvalContext&) override
    {
        const Spline* s = splineAt(*this, kInputCurve);
        if (!s)
            return;
        const std::vector<double> b = breaks(*s);
        double u = as<double>(kParameter);
        if (as<bool>(kTop))
            u = b.front() + u * (b.back() - b.front());
        const auto [span, rate] = toSpan(b, u);
        const curve::Sample p = curve::evaluate(*s, span);
        const glm::dvec3 d1 = p.d1 * rate, d2 = p.d2 * rate * rate;
        const double speed = glm::length(d1);
        const glm::dvec3 t = speed > 1e-12 ? d1 / speed : glm::dvec3(0.0);
        const glm::dvec3 side = d2 - t * glm::dot(d2, t);
        const double bend = glm::length(side);
        const glm::dvec3 n = bend > 1e-12 ? side / bend : glm::dvec3(0.0);
        setOutput(kPosition, p.p);
        setOutput(kTangent, d1);
        setOutput(kNormalizedTangent, t);
        setOutput(kNormal, side);
        setOutput(kNormalizedNormal, n);
        setOutput(kCurvatureRadius, bend > 1e-12 ? speed * speed / bend : 0.0);
    }
};

class NearestPointOnCurve : public Node
{
public:
    enum Attr
    {
        kInputCurve,
        kInPosition,
        kPosition,
        kParameter,
    };
    void compute(const EvalContext&) override
    {
        const Spline* s = splineAt(*this, kInputCurve);
        if (!s)
            return;
        const glm::dvec3 at = as<glm::dvec3>(kInPosition);
        const int spans = curve::spanCount(*s);
        const auto distance = [&](double u) { return glm::length(curve::pointAt(*s, std::clamp(u, 0.0, double(spans))) - at); };
        double best = 0.0, least = std::numeric_limits<double>::max();
        for (int i = 0; i <= spans * kSteps; ++i)
            if (const double d = distance(double(i) / kSteps); d < least)
            {
                least = d;
                best = double(i) / kSteps;
            }
        double lo = std::max(0.0, best - 1.0 / kSteps), hi = std::min(double(spans), best + 1.0 / kSteps);
        for (int i = 0; i < 60; ++i)
        {
            const double a = lo + (hi - lo) / 3.0, c = hi - (hi - lo) / 3.0;
            (distance(a) < distance(c) ? hi : lo) = distance(a) < distance(c) ? c : a;
        }
        const double u = (lo + hi) * 0.5;
        setOutput(kPosition, curve::pointAt(*s, u));
        setOutput(kParameter, toParameter(breaks(*s), u));
    }
};

/** Maya's motionPath: a place along a curve and, with follow, the frame its axes point along. */
class MotionPath : public Node
{
public:
    enum Attr
    {
        kGeometryPath,
        kUValue,
        kFractionMode,
        kFollow,
        kFrontAxis,
        kUpAxis,
        kInverseFront,
        kInverseUp,
        kWorldUpType,
        kWorldUpVector,
        kWorldUpMatrix,
        kFrontTwist,
        kUpTwist,
        kSideTwist,
        kRotateOrder,
        kAllCoordinates,
        kRotate,
        kOrientMatrix,
    };
    void compute(const EvalContext&) override
    {
        const Spline* s = splineAt(*this, kGeometryPath);
        if (!s)
            return;
        const double u = as<double>(kUValue);
        const double span = as<bool>(kFractionMode) ? spanAtFraction(*s, u) : toSpan(breaks(*s), u).first;
        const curve::Sample p = curve::evaluate(*s, span);
        setOutput(kAllCoordinates, p.p);
        if (!as<bool>(kFollow))
        {
            setOutput(kRotate, glm::dvec3(0.0));
            setOutput(kOrientMatrix, glm::dmat4(1.0));
            return;
        }
        glm::dvec3 front = glm::length(p.d1) > 1e-12 ? glm::normalize(p.d1) : glm::dvec3(1, 0, 0);
        glm::dvec3 up = worldUp(p);
        up -= front * glm::dot(up, front);
        up = glm::length(up) > 1e-9 ? glm::normalize(up) : perpendicular(front);
        const int f = int(std::clamp<int64_t>(as<int64_t>(kFrontAxis), 0, 2)), q = int(std::clamp<int64_t>(as<int64_t>(kUpAxis), 0, 2));
        if (as<bool>(kInverseFront))
            front = -front;
        if (as<bool>(kInverseUp))
            up = -up;
        glm::dmat3 m(1.0);
        const int r = f == q ? (f + 1) % 3 : 3 - f - q;
        m[f] = front;
        m[f == q ? (f + 2) % 3 : q] = up;
        m[r] = (f + 1) % 3 == (f == q ? (f + 2) % 3 : q) ? glm::cross(front, up) : glm::cross(up, front);
        glm::dmat4 twist(1.0);
        glm::dvec3 axis(0.0);
        axis[f] = 1.0;
        twist = glm::rotate(twist, glm::radians(as<double>(kFrontTwist)), axis);
        axis = glm::dvec3(0.0);
        axis[f == q ? (f + 2) % 3 : q] = 1.0;
        twist = glm::rotate(twist, glm::radians(as<double>(kUpTwist)), axis);
        axis = glm::dvec3(0.0);
        axis[r] = 1.0;
        twist = glm::rotate(twist, glm::radians(as<double>(kSideTwist)), axis);
        m = m * glm::dmat3(twist);
        setOutput(kRotate, matrixToEuler(m, RotateOrder(as<int64_t>(kRotateOrder))));
        setOutput(kOrientMatrix, glm::dmat4(m));
    }

private:
    static glm::dvec3 perpendicular(const glm::dvec3& v)
    {
        const glm::dvec3 a = std::abs(v.y) < 0.9 ? glm::dvec3(0, 1, 0) : glm::dvec3(1, 0, 0);
        return glm::normalize(a - v * glm::dot(a, v));
    }

    glm::dvec3 worldUp(const curve::Sample& p) const
    {
        const glm::dmat4& m = as<glm::dmat4>(kWorldUpMatrix);
        switch (as<int64_t>(kWorldUpType))
        {
        case 1: return glm::dvec3(m[3]) - p.p;
        case 2: return glm::dmat3(m) * as<glm::dvec3>(kWorldUpVector);
        case 3: return as<glm::dvec3>(kWorldUpVector);
        case 4: return p.d2;
        default: return {0, 1, 0};
        }
    }
};

/** Maya's set driven key curve: an animCurve whose keys are on its input rather than on time. */
class DrivenCurve : public Node
{
public:
    static constexpr int kInput = scene::anim::CurveNode::kCount;
    void compute(const EvalContext&) override
    {
        const std::string& text = as<std::string>(scene::anim::CurveNode::kKeys);
        if (text != mText)
        {
            mText = text;
            mCurve = scene::anim::curveOf(*this);
        }
        mCurve.pre = scene::anim::Infinity(std::clamp<int64_t>(as<int64_t>(scene::anim::CurveNode::kPreInfinity), 0, 4));
        mCurve.post = scene::anim::Infinity(std::clamp<int64_t>(as<int64_t>(scene::anim::CurveNode::kPostInfinity), 0, 4));
        setOutput(scene::anim::CurveNode::kOutput, mCurve.evaluate(as<double>(kInput)));
    }

private:
    std::string mText;
    scene::anim::Curve mCurve;
};

template <class T> void add(const char* name, const char* doc, std::vector<AttrDef> attrs)
{
    if (types::find(name))
        return;
    NodeType t;
    t.name = name;
    t.doc = doc;
    t.icon = "vector-spline";
    t.ownAttrs = std::move(attrs);
    t.create = [] { return std::make_unique<T>(); };
    types::registerType(std::move(t));
}
} // namespace curvenodes
} // namespace

void registerNodeTypes()
{
    using namespace curvenodes;
    const uint32_t out = AttrOutput;
    const auto flag = [](const char* name, const char* shortName, bool def) {
        return AttrDef{.name = name, .shortName = shortName, .type = PlugType::Bool, .defaultValue = def, .flags = kIn};
    };
    const auto choice = [](const char* name, const char* shortName, int64_t def, std::vector<std::string> names) {
        return AttrDef{
            .name = name, .shortName = shortName, .type = PlugType::Enum, .defaultValue = def, .flags = AttrInput | AttrStorable, .enumNames = std::move(names)};
    };
    if (const NodeType* base = types::find("animCurve"))
        for (const char* name : {"animCurveUU", "animCurveUA", "animCurveUL", "animCurveUT"})
            if (!types::find(name))
            {
                NodeType t;
                t.name = name;
                t.base = base;
                t.doc = "A set driven key curve: its keys are on its input instead of on time.";
                t.ownAttrs = {scalar("input", "i", 0.0, AttrInput | AttrStorable)};
                t.create = [] { return std::make_unique<DrivenCurve>(); };
                types::registerType(std::move(t));
            }
    add<CurveInfo>("curveInfo", "A curve's length. Connect a curve's worldSpace to inputCurve.",
                   {curveIn("inputCurve", "ic"), scalar("arcLength", "al", 0.0, out)});
    add<PointOnCurveInfo>(
        "pointOnCurveInfo", "The position, tangent and normal of a curve at a parameter.",
        {curveIn("inputCurve", "ic"), scalar("parameter", "pr", 0.0), flag("turnOnPercentage", "top", false),
         vec3("position", "p", out, {"positionX", "positionY", "positionZ"}, {"px", "py", "pz"}),
         vec3("normal", "n", out, {"normalX", "normalY", "normalZ"}, {"nx", "ny", "nz"}),
         vec3("normalizedNormal", "nn", out, {"normalizedNormalX", "normalizedNormalY", "normalizedNormalZ"}, {"nnx", "nny", "nnz"}),
         vec3("tangent", "t", out, {"tangentX", "tangentY", "tangentZ"}, {"tx", "ty", "tz"}),
         vec3("normalizedTangent", "nt", out, {"normalizedTangentX", "normalizedTangentY", "normalizedTangentZ"}, {"ntx", "nty", "ntz"}),
         scalar("curvatureRadius", "cr", 0.0, out)});
    add<NearestPointOnCurve>("nearestPointOnCurve", "The point of a curve closest to a position.",
                             {curveIn("inputCurve", "ic"), vec3("inPosition", "ip", kIn, {"inPositionX", "inPositionY", "inPositionZ"}, {"ipx", "ipy", "ipz"}),
                              vec3("position", "p", out, {"positionX", "positionY", "positionZ"}, {"px", "py", "pz"}),
                              scalar("parameter", "pr", 0.0, out)});
    add<MotionPath>(
        "motionPath", "A place along a curve, with the rotation that follows it.",
        {curveIn("geometryPath", "gp"), scalar("uValue", "u", 0.0), flag("fractionMode", "fm", false), flag("follow", "f", true),
         choice("frontAxis", "fa", 1, {"X", "Y", "Z"}), choice("upAxis", "ua", 2, {"X", "Y", "Z"}), flag("inverseFront", "if", false),
         flag("inverseUp", "iu", false), choice("worldUpType", "wut", 0, {"Scene Up", "Object Up", "Object Rotation Up", "Vector", "Normal"}),
         vec3("worldUpVector", "wu", kIn, {"worldUpVectorX", "worldUpVectorY", "worldUpVectorZ"}, {"wux", "wuy", "wuz"}, {0, 1, 0}),
         AttrDef{.name = "worldUpMatrix", .shortName = "wum", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrStorable},
         scalar("frontTwist", "ft", 0.0), scalar("upTwist", "ut", 0.0), scalar("sideTwist", "st", 0.0),
         choice("rotateOrder", "ro", 0, {"xyz", "yzx", "zxy", "xzy", "yxz", "zyx"}),
         vec3("allCoordinates", "ac", out, {"xCoordinate", "yCoordinate", "zCoordinate"}, {"xc", "yc", "zc"}),
         vec3("rotate", "r", out, {"rotateX", "rotateY", "rotateZ"}, {"rx", "ry", "rz"}),
         AttrDef{.name = "orientMatrix", .shortName = "om", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = out}});
}
} // namespace lila::mayacompat
