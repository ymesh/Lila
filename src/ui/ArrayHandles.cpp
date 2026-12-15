#include "ui/ArrayHandles.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/ArrayGroup.h"
#include "scene/Graph.h"
#include "scene/LastOp.h"
#include "scene/MeshNodes.h"
#include "scene/NodeBounds.h"
#include "scene/Transform.h"
#include "scene/TransformOps.h"
#include "ui/Actions.h"
#include "ui/NodeHandles.h"
#include "ui/ToolColors.h"
#include "ui/ViewportToolMath.h"
#include "ui/ViewportTool.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>

namespace lila::ui::arrayHandles
{
namespace
{
using nlohmann::json;
using scene::ArrayGroup;
using scene::NodeId;

constexpr double kHandleRadius = 10.0; // px
constexpr double kCountReach = 18.0;   // px past the last copy, so a count handle never sits on a spacing handle
constexpr int kMaxCount = scene::arrays::kMaxCount;
constexpr Handle kHandles[] = {Handle::Spacing, Handle::Count, Handle::SpacingB, Handle::CountB, Handle::Angle, Handle::Step, Handle::Rise};

const glm::vec4 kIdle(0.72f, 0.72f, 0.72f, 1.0f);
const glm::vec4 kGuide(0.85f, 0.85f, 0.85f, 0.8f);

QString cm(double v) { return QString::number(v, 'f', std::abs(v) < 10.0 ? 2 : 1) + " cm"; }

json vecJson(const glm::dvec3& v) { return json::array({v.x, v.y, v.z}); }

/** The parameter along the line (p, unit u) of its closest point to the ray (o, unit d). */
double lineParam(const glm::dvec3& p, const glm::dvec3& u, const glm::dvec3& o, const glm::dvec3& d)
{
    const glm::dvec3 w = p - o;
    const double b = glm::dot(u, d), denom = 1.0 - b * b;
    if (denom < 1e-9)
        return 0.0;
    return (b * glm::dot(d, w) - glm::dot(u, w)) / denom;
}

/** Degrees from `from` to `to` about unit `axis`, right handed, in (-180, 180]. */
double angleAbout(const glm::dvec3& from, const glm::dvec3& to, const glm::dvec3& axis)
{
    return glm::degrees(std::atan2(glm::dot(glm::cross(from, to), axis), glm::dot(from, to)));
}

glm::dvec3 rotateAbout(const glm::dvec3& v, const glm::dvec3& axis, double degrees)
{
    return glm::dvec3(glm::rotate(glm::dmat4(1.0), glm::radians(degrees), axis) * glm::dvec4(v, 0.0));
}

/** One array as its handles see it, in world space. */
struct Rig
{
    geo::ArrayLayout l;
    /** The array's world axes, scale included: its settings are in this space. */
    glm::dmat3 axes{1.0};
    /** What radial copies turn about: the array's pivot. */
    glm::dvec3 center{0.0};
    /** The sources' pivot: where copy 0 sits. */
    glm::dvec3 pivot{0.0};
    std::vector<glm::dmat4> xf;

    explicit Rig(const scene::Node& n)
    {
        scene::Graph& g = scene::Graph::current();
        l = scene::arrays::layout(n);
        axes = glm::dmat3(n.as<glm::dmat4>(scene::Transform::kWorldMatrix));
        center = scene::xformops::worldPivot(g, n.id());
        const std::vector<NodeId> srcs = scene::arrays::sources(g, n.id());
        for (NodeId s : srcs)
            pivot += scene::xformops::worldPivot(g, s);
        pivot = srcs.empty() ? center : pivot / double(srcs.size());
        xf = scene::arrays::copyTransforms(n);
    }

    glm::dvec3 worldAxis(int local) const
    {
        const glm::dvec3 a = axes[local];
        const double len = glm::length(a);
        return len > 1e-12 ? a / len : glm::dvec3(local == 0, local == 1, local == 2);
    }

    glm::dvec3 copyPivot(int k) const { return glm::dvec3(xf[size_t(std::clamp(k, 0, int(xf.size()) - 1))] * glm::dvec4(pivot, 1.0)); }

    /** The grid's in-plane axes: the two other than the turning axis. */
    std::pair<int, int> planeAxes() const { return {l.axis == 0 ? 1 : 0, l.axis == 2 ? 1 : 2}; }

    glm::dvec3 gridPivot(int a, int b) const
    {
        auto [ia, ib] = planeAxes();
        glm::dvec3 cell(0.0);
        cell[ia] = a;
        cell[ib] = b;
        return pivot + axes * (l.offset * cell);
    }

    glm::dvec3 ringStart() const
    {
        const glm::dvec3 axis = worldAxis(l.axis);
        glm::dvec3 v = pivot - center;
        v -= axis * glm::dot(v, axis);
        // A source on the axis has no radius to turn about; the handles still need somewhere to sit.
        if (glm::length(v) < 1e-6)
            return worldAxis(planeAxes().first) * 50.0;
        return v;
    }

    std::optional<QPointF> pos(Handle h, const ViewInfo& view) const
    {
        auto beyond = [&](const glm::dvec3& last, const glm::dvec3& before) -> std::optional<QPointF> {
            std::optional<QPointF> a = view.project(last), b = view.project(before);
            if (!a)
                return std::nullopt;
            QPointF dir = b ? *a - *b : QPointF(1, 0);
            const double len = std::hypot(dir.x(), dir.y());
            dir = len > 1e-6 ? dir / len : QPointF(1, 0);
            return *a + dir * kCountReach;
        };
        switch (l.mode)
        {
        case geo::ArrayMode::Linear:
            if (h == Handle::Spacing)
                return view.project(copyPivot(1));
            if (h == Handle::Count)
                return beyond(copyPivot(l.count - 1), pivot);
            return std::nullopt;
        case geo::ArrayMode::Grid:
        {
            auto [a, b] = planeAxes();
            const int na = l.gridCount[a], nb = l.gridCount[b];
            if (h == Handle::Spacing)
                return view.project(gridPivot(1, 0));
            if (h == Handle::SpacingB)
                return view.project(gridPivot(0, 1));
            if (h == Handle::Count)
                return beyond(gridPivot(std::max(na - 1, 1), 0), pivot);
            if (h == Handle::CountB)
                return beyond(gridPivot(0, std::max(nb - 1, 1)), pivot);
            return std::nullopt;
        }
        case geo::ArrayMode::Radial:
        {
            const glm::dvec3 axis = worldAxis(l.axis);
            const double step = geo::arrayStepAngle(l);
            const double span = l.stepAngle ? l.angle * (l.count - 1) : l.angle;
            const int n = std::max(l.count, 1);
            if (h == Handle::Step)
                return view.project(center + rotateAbout(ringStart(), axis, step) + axis * l.rise);
            if (h == Handle::Angle && !l.stepAngle)
                return view.project(center + rotateAbout(ringStart() * 1.25, axis, span) + axis * (l.rise * (n - 1)));
            if (h == Handle::Rise)
                return view.project(center + axis * (l.rise * (n - 1)));
            return std::nullopt;
        }
        }
        return std::nullopt;
    }

    QString label(Handle h) const
    {
        auto [a, b] = planeAxes();
        switch (h)
        {
        case Handle::Spacing:
            return l.mode == geo::ArrayMode::Linear ? "Spacing " + cm(glm::length(axes * l.offset)) : "Spacing " + cm(l.offset[a] * glm::length(axes[a]));
        case Handle::SpacingB: return "Spacing " + cm(l.offset[b] * glm::length(axes[b]));
        case Handle::Count: return QString("%1 copies").arg(l.mode == geo::ArrayMode::Grid ? l.gridCount[a] : l.count);
        case Handle::CountB: return QString("%1 copies").arg(l.gridCount[b]);
        case Handle::Angle: return QString("Angle %1°").arg(l.angle, 0, 'f', 0);
        case Handle::Step: return QString("%1 copies").arg(l.count);
        case Handle::Rise: return "Rise " + cm(l.rise);
        }
        return {};
    }

    void drawGuides(OverlayPainter& p, const ViewInfo& view) const
    {
        auto pt = [&](const glm::dvec3& w) { return view.project(w); };
        std::vector<QPointF> guide;
        switch (l.mode)
        {
        case geo::ArrayMode::Linear:
            for (int k = 0; k < std::max(l.count, 1); ++k)
                if (auto q = pt(copyPivot(k)))
                    guide.push_back(*q);
            p.dashedPolyline(guide, 1.5f, 6.0f, kGuide);
            break;
        case geo::ArrayMode::Grid:
        {
            auto [a, b] = planeAxes();
            const int na = l.gridCount[a], nb = l.gridCount[b];
            for (auto [i, j] : {std::pair{0, 0}, {std::max(na - 1, 1), 0}, {std::max(na - 1, 1), std::max(nb - 1, 1)}, {0, std::max(nb - 1, 1)}})
                if (auto q = pt(gridPivot(i, j)))
                    guide.push_back(*q);
            p.dashedPolyline(guide, 1.5f, 6.0f, kGuide, true);
            break;
        }
        case geo::ArrayMode::Radial:
        {
            const glm::dvec3 axis = worldAxis(l.axis);
            const int n = std::max(l.count, 1);
            const double span = l.stepAngle ? l.angle * (n - 1) : l.angle;
            const int segments = std::max(8, int(std::abs(span) / 5.0));
            for (int i = 0; i <= segments; ++i)
            {
                const double t = double(i) / segments;
                if (auto q = pt(center + rotateAbout(ringStart(), axis, span * t) + axis * (l.rise * (n - 1) * t)))
                    guide.push_back(*q);
            }
            p.dashedPolyline(guide, 1.5f, 6.0f, kGuide);
            if (auto c = pt(center), top = pt(center + axis * (l.rise * (n - 1))); c && top)
                p.line(*c, *top, 1.5f, kGuide);
            break;
        }
        }
    }
};

int pick(QPointF px, const Rig& rig, const ViewInfo& view)
{
    int best = -1;
    double bestD = kHandleRadius;
    for (Handle h : kHandles)
        if (std::optional<QPointF> at = rig.pos(h, view); at && distPx(*at, px) < bestD)
        {
            bestD = distPx(*at, px);
            best = int(h);
        }
    return best;
}

/** The array call Edit > Array made, when it is still the adjustable last op: handle edits then re-run it, so the popup keeps up. */
bool madeByLiveOp(const scene::Node& array)
{
    namespace lo = scene::lastOp;
    const lo::Op* op = lo::current();
    if (!op || op->command != "array" || !lo::live() || op->call.value("edit", true) || !op->call.contains("args"))
        return false;
    scene::Graph& g = scene::Graph::current();
    std::vector<std::string> made, given;
    for (NodeId s : scene::arrays::sources(g, array.id()))
        made.push_back(g.node(s)->name());
    for (const json& a : op->call["args"])
        if (a.is_string())
        {
            const std::string path = a.get<std::string>();
            given.push_back(path.substr(path.find_last_of('|') + 1));
        }
    std::ranges::sort(made);
    std::ranges::sort(given);
    return made == given && g.isSelected(array.id());
}

/** Drags one handle: the attribute changes live with undo off; release puts it back and makes the change one undo step. */
class ArrayDrag final : public nodeHandles::Drag
{
public:
    ArrayDrag(Handle h, const scene::Node& array) : mHandle(h), mArray(array.id())
    {
        const Rig rig(array);
        mDragAngle = rig.l.angle;
    }

    void move(QPointF px, const ViewInfo& view, Qt::KeyboardModifiers mods) override
    {
        scene::Graph& g = scene::Graph::current();
        const scene::Node* n = g.node(mArray);
        if (!n)
            return;
        const Rig rig(*n);
        glm::dvec3 o, d;
        view.ray(px, o, d);
        auto along = [&](const glm::dvec3& from, const glm::dvec3& dir) { return lineParam(from, dir, o, d); };
        const geo::ArrayLayout& l = rig.l;
        switch (mHandle)
        {
        case Handle::Spacing:
        case Handle::Count:
        case Handle::SpacingB:
        case Handle::CountB:
        {
            if (l.mode == geo::ArrayMode::Linear)
            {
                const glm::dvec3 step = rig.axes * l.offset;
                const double len = glm::length(step);
                if (len < 1e-9)
                    return;
                const glm::dvec3 dir = step / len;
                const double t = along(rig.pivot, dir);
                if (mHandle == Handle::Spacing)
                {
                    if (std::abs(t) > 1e-3)
                        set("offset", ArrayGroup::kOffset, glm::inverse(rig.axes) * (dir * t));
                }
                else
                    set("count", ArrayGroup::kCopies, int64_t(std::clamp(int(std::lround(t / len)) + 1, 2, kMaxCount)));
                return;
            }
            auto [a, b] = rig.planeAxes();
            const bool second = mHandle == Handle::SpacingB || mHandle == Handle::CountB;
            const int axis = second ? b : a;
            const double t = along(rig.pivot, rig.worldAxis(axis));
            const double scale = glm::length(rig.axes[axis]);
            if (mHandle == Handle::Spacing || mHandle == Handle::SpacingB)
            {
                if (std::abs(t) > 1e-3)
                {
                    glm::dvec3 spacing = l.offset;
                    spacing[axis] = t / std::max(scale, 1e-12);
                    set("spacing", ArrayGroup::kSpacing, spacing);
                }
            }
            else
            {
                const double cell = std::abs(l.offset[axis]) * scale;
                if (cell > 1e-9)
                {
                    static const char* const kNames[] = {"count", "countY", "countZ"};
                    static const int kAttrs[] = {ArrayGroup::kCopies, ArrayGroup::kCountY, ArrayGroup::kCountZ};
                    set(kNames[axis], kAttrs[axis], int64_t(std::clamp(int(std::lround(std::abs(t) / cell)) + 1, 1, kMaxCount)));
                }
            }
            return;
        }
        case Handle::Step:
        case Handle::Angle:
        {
            const glm::dvec3 axis = rig.worldAxis(l.axis);
            const double dn = glm::dot(d, axis);
            if (std::abs(dn) < 1e-9)
                return;
            glm::dvec3 v = o + d * (glm::dot(rig.center - o, axis) / dn) - rig.center;
            v -= axis * glm::dot(v, axis);
            if (glm::length(v) < 1e-9)
                return;
            double a = angleAbout(rig.ringStart(), v, axis);
            if (mHandle == Handle::Step)
            {
                if (a <= 0.0)
                    a += 360.0;
                int count;
                if (l.stepAngle)
                {
                    set("angle", ArrayGroup::kAngle, std::round(a));
                    return;
                }
                const bool ring = std::abs(std::abs(l.angle) - 360.0) < 1e-6;
                count = ring ? int(std::lround(360.0 / a)) : int(std::lround(l.angle / a)) + 1;
                set("count", ArrayGroup::kCopies, int64_t(std::clamp(count, 2, kMaxCount)));
                return;
            }
            // Unwrapped against the last value so the arc can sweep past 180 and on to a full turn.
            double next = a;
            while (next - mDragAngle > 180.0)
                next -= 360.0;
            while (next - mDragAngle < -180.0)
                next += 360.0;
            mDragAngle = next;
            double angle = std::clamp(std::round(next), 1.0, 360.0);
            if (mods & Qt::ControlModifier)
                angle = std::clamp(std::round(angle / 15.0) * 15.0, 15.0, 360.0);
            if (angle > 355.0)
                angle = 360.0;
            set("angle", ArrayGroup::kAngle, angle);
            return;
        }
        case Handle::Rise:
        {
            const int count = std::max(l.count, 2);
            set("rise", ArrayGroup::kRise, along(rig.center, rig.worldAxis(l.axis)) / double(count - 1));
            return;
        }
        }
    }

    void release(bool moved) override
    {
        if (!moved || !mSaved)
            return;
        scene::Graph& g = scene::Graph::current();
        const scene::Node* n = g.node(mArray);
        const bool rerun = n && madeByLiveOp(*n);
        const std::string plug = n ? n->path() + "." + mFlag : std::string();
        cancel();
        try
        {
            if (rerun)
                scene::lastOp::rerun({{mFlag, mValue}}, CallSource::UI, false);
            else if (!plug.empty())
                ops::execute("setAttr", {{"args", json::array({plug, mValue})}}, CallSource::UI);
        }
        catch (const std::exception& e)
        {
            log::warn("Array: {}", e.what());
        }
    }

    void cancel() override
    {
        if (!mSaved)
            return;
        withoutUndo([&](scene::Graph& g) { g.setValue({mArray, mAttr, -1}, *mSaved); });
        mSaved.reset();
    }

    QString readout() const override
    {
        const scene::Node* n = scene::Graph::current().node(mArray);
        return n ? Rig(*n).label(mHandle) : QString();
    }

private:
    template <class F> void withoutUndo(F&& f)
    {
        scene::Graph& g = scene::Graph::current();
        UndoStack& u = UndoStack::get();
        const bool was = u.enabled();
        u.setEnabled(false);
        if (g.node(mArray))
            f(g);
        u.setEnabled(was);
        viewportTools::requestRedraw();
    }

    void set(const char* flag, int attr, scene::PlugValue v)
    {
        if (mSaved && attr != mAttr)
            cancel();
        if (!mSaved)
            mSaved = scene::Graph::current().storedValue({mArray, attr, -1});
        mAttr = attr;
        mFlag = flag;
        if (const auto* vec = std::get_if<glm::dvec3>(&v))
            mValue = vecJson(*vec);
        else if (const auto* i = std::get_if<int64_t>(&v))
            mValue = *i;
        else if (const auto* f = std::get_if<double>(&v))
            mValue = *f;
        withoutUndo([&](scene::Graph& g) { g.setValue({mArray, attr, -1}, std::move(v)); });
    }

    Handle mHandle;
    NodeId mArray;
    double mDragAngle = 0.0;
    std::optional<scene::PlugValue> mSaved;
    int mAttr = -1;
    std::string mFlag;
    json mValue;
};
} // namespace

std::optional<QPointF> handlePos(const scene::Node& array, Handle h, const ViewInfo& view) { return Rig(array).pos(h, view); }

json makeCall(const std::vector<NodeId>& objects)
{
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    json args = json::array();
    geo::Bounds b;
    for (NodeId id : objects)
    {
        scene::Node* n = g.node(id);
        if (!n)
            continue;
        args.push_back(n->fullPath());
        std::vector<NodeId> tree{id};
        for (NodeId c : g.descendants(id))
            tree.push_back(c);
        for (NodeId t : tree)
            if (geo::Bounds w = scene::worldBounds(g, t); w.valid())
            {
                b.extend(w.min);
                b.extend(w.max);
            }
    }
    // Copies a quarter of their own size apart, so a small part makes a tight row rather than one 100 cm long.
    const glm::dvec3 size = b.size();
    const double biggest = std::max({size.x, size.y, size.z});
    auto gap = [&](double extent) { return (extent > 1e-6 ? extent : biggest > 1e-6 ? biggest : 80.0) * 1.25; };
    const bool zUp = std::abs(scene::sceneUp().z) > 0.5;
    const double across = std::max(size.x, zUp ? size.y : size.z);
    glm::dvec3 spacing(gap(size.x), gap(size.y), gap(size.z));
    return {{"args", args},
            {"edit", false},
            {"mode", "linear"},
            {"count", 5},
            {"offset", vecJson({gap(size.x), 0.0, 0.0})},
            {"rotate", vecJson(glm::dvec3(0.0))},
            {"scale", vecJson(glm::dvec3(1.0))},
            {"radius", std::max(gap(across) * 1.6, 1.0)},
            {"centerAt", "original"},
            {"axis", zUp ? "z" : "y"},
            {"angle", 360.0},
            {"angleMode", "total"},
            {"rise", 0.0},
            {"countY", zUp ? 3 : 1},
            {"countZ", zUp ? 1 : 3},
            {"spacing", vecJson(spacing)}};
}

void registerArrayHandles()
{
    if (!nodeHandles::registry().find("array.handles"))
        nodeHandles::add({
            .id = "array.handles",
            .nodeType = "array",
            .draw =
                [](OverlayPainter& p, const nodeHandles::Context& c, int hovered, int active) {
                    LILA_ZONE();
                    const Rig rig(c.node);
                    rig.drawGuides(p, c.view);
                    for (Handle h : kHandles)
                        if (std::optional<QPointF> at = rig.pos(h, c.view))
                        {
                            const bool hot = int(h) == hovered || int(h) == active;
                            p.disc(*at, 7.0f, kHandleRim, 16);
                            p.disc(*at, 5.0f, hot ? kHotColor : kIdle, 16);
                            p.label(*at + QPointF(12, -10), rig.label(h), hot ? kHotColor : kIdle);
                        }
                },
            .pick = [](QPointF px, const nodeHandles::Context& c) { return pick(px, Rig(c.node), c.view); },
            .begin = [](int handle, QPointF, const nodeHandles::Context& c) -> std::unique_ptr<nodeHandles::Drag> {
                return std::make_unique<ArrayDrag>(Handle(handle), c.node);
            },
        });

    actions::add({
        .id = "edit.array",
        .label = "Array",
        .category = "Edit",
        .run =
            [] {
                scene::Graph& g = scene::Graph::current();
                std::vector<NodeId> ids;
                for (NodeId id : g.selection())
                    if (scene::Node* n = g.node(id); n && n->type().isA("transform"))
                        ids.push_back(id);
                ids = scene::xformops::topLevel(g, ids);
                if (ids.empty())
                {
                    log::warn("Array: select the objects to array first");
                    return;
                }
                try
                {
                    ops::execute("array", makeCall(ids), CallSource::UI);
                }
                catch (const CommandError& e)
                {
                    log::error("{}", e.what());
                }
            },
        .doc = "Makes a live array of the selected objects, starting with a row of five. Pick Row, Ring or Grid and the counts in the "
               "popup. Drag the handles on the selected array for spacing, count, angle and rise. Undo removes it. Bake Array makes the copies real.",
        .python = "lila.nodes.array(*lila.nodes.selected(), mode=\"radial\", count=8, radius=100)",
        .keywords = {"repeat", "duplicate", "clone", "cloner", "radial", "circular", "grid", "linear", "instances", "mash"},
    });
    actions::add({
        .id = "edit.bakeArray",
        .label = "Bake Array",
        .category = "Edit",
        .doc = "Turns the selected arrays into plain groups of real objects, instances of the sources, where the copies were.",
        .command = "bakeArray",
        .call = json::object(),
    });
}
} // namespace lila::ui::arrayHandles
