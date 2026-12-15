#include "ui/RetopoDrawTool.h"

#include "ops/Command.h"
#include "ops/Undo.h"
#include "core/Log.h"
#include "core/PrefStore.h"
#include "core/Profile.h"
#include "geo/Normals.h"
#include "geo/Topology.h"
#include "retopo/RetopoCommands.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Modifiers.h"
#include "ui/Actions.h"
#include "ui/CursorBadges.h"
#include "ui/GizmoMath.h"
#include "ui/KnifeTool.h"
#include "ui/NodeLookup.h"
#include "ui/OptionBox.h"
#include "ui/RetopoPolesTool.h"
#include "ui/SurfaceSnap.h"
#include "ui/ToolColors.h"
#include "ui/TopologyTool.h"
#include "ui/UiCommon.h"
#include "ui/ViewportToolMath.h"

#include <QApplication>
#include <QInputDialog>
#include <QPainter>
#include <QPixmap>
#include <QTimer>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <numeric>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <functional>

namespace lila::ui
{
namespace
{
using geo::Index;
using geo::kInvalid;

constexpr double kWeldRadius = 10.0; // px
constexpr const char* kExtrudeAnglePref = "/retopoDraw/extrudeAngle";
constexpr const char* kSnapAnglePref = "/retopoDraw/snapAngle";
constexpr const char* kSnapSpacePref = "/retopoDraw/snapSpace";
constexpr const char* kMergeBadge = "retopo.draw.merge";

// Overlay colours are sRGB; the 3D streams take linear.
const glm::vec4 kDotFill(0.95f, 0.95f, 0.95f, 1.0f);
const glm::vec4 kDotRim(0.08f, 0.08f, 0.08f, 1.0f);
const glm::vec4 kGhostDot(0.6f, 0.6f, 0.6f, 0.8f);
const glm::vec4 kFillPreview(0.55f, 0.55f, 0.55f, 0.5f);
const glm::vec4 kDeleteFace(0.8f, 0.8f, 0.8f, 0.6f);

bool insidePolygon(QPointF p, const std::vector<QPointF>& poly)
{
    bool in = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++)
        if ((poly[i].y() > p.y()) != (poly[j].y() > p.y()) &&
            p.x() < (poly[j].x() - poly[i].x()) * (p.y() - poly[i].y()) / (poly[j].y() - poly[i].y()) + poly[i].x())
            in = !in;
    return in;
}

bool convex(const std::vector<QPointF>& poly)
{
    int sign = 0;
    for (size_t i = 0; i < poly.size(); ++i)
    {
        QPointF a = poly[i], b = poly[(i + 1) % poly.size()], c = poly[(i + 2) % poly.size()];
        double cr = (b.x() - a.x()) * (c.y() - b.y()) - (b.y() - a.y()) * (c.x() - b.x());
        int s = cr > 0.0 ? 1 : cr < 0.0 ? -1 : 0;
        if (s == 0)
            return false;
        if (sign == 0)
            sign = s;
        else if (s != sign)
            return false;
    }
    return true;
}

/** Tab never reaches widgets (focus chain), and the tool needs its release too; this sees keys first. */
class RetopoDrawKeyFilter : public QObject
{
public:
    explicit RetopoDrawKeyFilter(RetopoDrawTool* tool) : mTool(tool) {}

    bool eventFilter(QObject* obj, QEvent* e) override
    {
        if (e->type() != QEvent::KeyPress && e->type() != QEvent::KeyRelease && e->type() != QEvent::ShortcutOverride)
            return false;
        auto* k = static_cast<QKeyEvent*>(e);
        // The fill preview and delete cursor follow Shift, Ctrl and Alt without waiting for the mouse to move.
        if ((k->key() == Qt::Key_Shift || k->key() == Qt::Key_Control || k->key() == Qt::Key_Alt) && e->type() != QEvent::ShortcutOverride)
            viewportTools::requestRedraw();
        QWidget* focus = QApplication::focusWidget();
        if (!focus || obj != focus || !focus->inherits("lila::ui::ViewportWidget"))
            return false;
        // Shift+Tab arrives as Backtab.
        if (k->key() == Qt::Key_Tab || k->key() == Qt::Key_Backtab)
        {
            if (e->type() == QEvent::ShortcutOverride)
            {
                e->accept();
                return true;
            }
            if (!k->isAutoRepeat())
                mTool->setTabDown(e->type() == QEvent::KeyPress);
            return true;
        }
        if (e->type() == QEvent::KeyPress && k->key() == Qt::Key_Escape && k->modifiers() == Qt::NoModifier)
        {
            // Leaving deletes the tool, so it has to wait until this event is done with it.
            QTimer::singleShot(0, [] { viewportTools::set(nullptr); });
            return true;
        }
        return false;
    }

private:
    RetopoDrawTool* mTool;
};
} // namespace

RetopoDrawTool::RetopoDrawTool(scene::NodeId reference, std::string retopoName) : mReference(reference), mRetopoName(std::move(retopoName)) {}

RetopoDrawTool::~RetopoDrawTool() = default;

void RetopoDrawTool::activate()
{
    mFilter = std::make_unique<RetopoDrawKeyFilter>(this);
    qApp->installEventFilter(mFilter.get());
    cursorBadges::add({kMergeBadge, "arrow-merge", [this](const ViewportState&) { return merging(); }, "Vertex merges on release"});
    refresh();
    log::info("Retopo Draw on {} into {}: click dots, Shift-click to fill or place an angle-snapped dot. Ctrl-drag loops, "
              "Tab-drag extends (with Shift a whole loop, with Ctrl up to the extrude angle). Shift-drag relaxes, drag moves a vertex, edge "
              "or face. Ctrl+MMB-drag moves a loop, Ctrl+Shift-click deletes, Ctrl+Shift+Alt-click deletes a loop, Esc exits",
              mRefMesh ? scene::Graph::current().node(mReference)->path() : std::string("(no reference)"), mRetopoName);
}

void RetopoDrawTool::deactivate()
{
    cursorBadges::remove(kMergeBadge);
    if (mFilter)
        qApp->removeEventFilter(mFilter.get());
    mFilter.reset();
}

double RetopoDrawTool::extrudeAngle() { return std::clamp(PrefStore::get().value<double>("general", kExtrudeAnglePref, 30.0), 1.0, 179.0); }

void RetopoDrawTool::setExtrudeAngle(double degrees)
{
    PrefStore::get().set("general", kExtrudeAnglePref, std::clamp(degrees, 1.0, 179.0));
    viewportTools::requestRedraw();
}

double RetopoDrawTool::snapAngle() { return std::clamp(PrefStore::get().value<double>("general", kSnapAnglePref, 15.0), 0.1, 180.0); }

void RetopoDrawTool::setSnapAngle(double degrees)
{
    PrefStore::get().set("general", kSnapAnglePref, std::clamp(degrees, 0.1, 180.0));
    viewportTools::requestRedraw();
}

bool RetopoDrawTool::snapObjectSpace() { return PrefStore::get().value<std::string>("general", kSnapSpacePref, "object") != "world"; }

void RetopoDrawTool::setSnapObjectSpace(bool object)
{
    PrefStore::get().set("general", kSnapSpacePref, std::string(object ? "object" : "world"));
    viewportTools::requestRedraw();
}

bool RetopoDrawTool::setReference(scene::NodeId reference)
{
    scene::Graph& g = scene::Graph::current();
    scene::Node* ref = g.node(reference);
    if (!ref || !ref->type().isA("mesh"))
        return false;
    scene::Node* retopo = retopoNode();
    if (retopo && retopo->id() == reference)
    {
        log::warn("Set Retopo Reference: the retopo mesh can't be its own reference");
        return false;
    }
    if (retopo && !run("retopoDrawSetReference", {{"mesh", retopo->path()}, {"reference", ref->path()}}))
        return false;
    mReference = reference;
    refresh();
    log::info("Retopo reference: {}", ref->path());
    viewportTools::requestRedraw();
    return true;
}

void RetopoDrawTool::refresh()
{
    LILA_ZONE();

    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    scene::Node* ref = g.node(mReference);
    scene::MeshPtr refMesh = ref && ref->type().isA("mesh") ? ref->as<scene::MeshPtr>(scene::MeshNode::kOutMesh) : nullptr;
    glm::dmat4 refWorld = ref ? ref->as<glm::dmat4>(scene::Transform::kWorldMatrix) : glm::dmat4(1.0);
    if (refMesh != mRefMesh || refWorld != mRefWorld)
    {
        mRefMesh = refMesh;
        mRefWorld = refWorld;
        if (refMesh)
        {
            geo::Mesh world = *refMesh;
            world.compact();
            for (glm::dvec3& p : world.positions())
                p = glm::dvec3(refWorld * glm::dvec4(p, 1.0));
            mRefBvh.build(world);
            mRefFaceNormals = geo::faceNormals(world);
        }
        else
        {
            mRefBvh = geo::MeshBvh();
            mRefFaceNormals.clear();
        }
    }
    mRetopo = nullptr;
    mDrawOffset = 0.0;
    mSymmetry.reset();
    if (scene::Node* n = retopoNode())
    {
        mRetopoId = n->id();
        mRetopoName = n->path();
        mRetopo = scene::modifiers::cage(g, n->id());
        mRetopoWorld = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        mDrawOffset = scene::drawOffset(*n);
        mSymmetry = scene::symmetrySpec(*n);
        const std::string& dots = n->as<std::string>(scene::MeshNode::kRetopoDrawDots);
        if (dots != mDotsText || mRetopoWorld != mDotsWorld)
        {
            mDotsText = dots;
            mDotsWorld = mRetopoWorld;
            mDots = retopo::retopoDrawDots(*n);
        }
        const std::string& guides = n->as<std::string>(scene::MeshNode::kRetopoGuides);
        if (guides != mGuidesText)
        {
            mGuidesText = guides;
            mGuides = retopo::retopoGuides(*n);
        }
    }
    else
    {
        mDots.clear();
        mDotsText.clear();
        mGuides.clear();
        mGuidesText.clear();
    }
    if (mHover.dot >= int(mDots.size()))
        mHover.dot = -1;
    if (!mRetopo || mAnchorPoint >= mRetopo->pointCapacity() || !mRetopo->pointValid(mAnchorPoint))
        mAnchorPoint = kInvalid;
}

scene::Node* RetopoDrawTool::retopoNode() const
{
    scene::Graph& g = scene::Graph::current();
    if (scene::Node* n = g.node(mRetopoId); n && n->type().isA("mesh"))
        return n;
    scene::Node* n = findNode(mRetopoName);
    return n && n->type().isA("mesh") ? n : nullptr;
}

bool RetopoDrawTool::deleting() const
{
    Qt::KeyboardModifiers m = QGuiApplication::queryKeyboardModifiers();
    // Ctrl+Shift as in the Knife; Ctrl+Alt as in the Topology tool.
    return (m & Qt::ControlModifier) && (m & (Qt::ShiftModifier | Qt::AltModifier)) && (mDrag == Drag::None || mDrag == Drag::DeleteClick);
}

std::vector<Index> RetopoDrawTool::deleteEdgesAt(QPointF px, const ViewInfo& view) const
{
    // Ctrl+Alt without Shift takes the face even right by an edge.
    if (!mRetopo || !(mMods & Qt::ShiftModifier))
        return {};
    const bool loop = mMods & Qt::AltModifier;
    const Hover h = pick(px, view, loop);
    if (h.edge == kInvalid)
        return {};
    std::vector<Index> edges = loop ? geo::edgeLoop(*mRetopo, h.edge) : std::vector<Index>{h.edge};
    std::erase_if(edges, [&](Index e) { return mRetopo->isBoundaryEdge(e); });
    return edges;
}

std::optional<QCursor> RetopoDrawTool::cursor() const
{
    return deleting() ? std::optional<QCursor>(deleteCursor()) : std::nullopt;
}

glm::dvec3 RetopoDrawTool::pointWorld(Index p) const { return glm::dvec3(mRetopoWorld * glm::dvec4(mRetopo->position(p), 1.0)); }

bool RetopoDrawTool::surfaceHit(QPointF px, const ViewInfo& view, glm::dvec3& out) const
{
    if (mRefBvh.empty())
        return false;
    glm::dvec3 o, d;
    view.ray(px, o, d);
    geo::BvhHit hit;
    if (!mRefBvh.raycast(o, d, hit))
        return false;
    out = hit.point;
    return true;
}

glm::dvec3 RetopoDrawTool::onSurface(const glm::dvec3& p) const
{
    geo::BvhClosest c;
    return !mRefBvh.empty() && mRefBvh.closestPoint(p, c) ? c.point : p;
}

glm::dvec3 RetopoDrawTool::onSurfaceAlong(const glm::dvec3& p, const glm::dvec3& axis) const
{
    geo::BvhHit up, down;
    bool hitUp = !mRefBvh.empty() && mRefBvh.raycast(p, axis, up);
    bool hitDown = !mRefBvh.empty() && mRefBvh.raycast(p, -axis, down);
    if (hitUp && (!hitDown || up.t < down.t))
        return up.point;
    if (hitDown)
        return down.point;
    return onSurface(p);
}

std::optional<glm::dvec3> RetopoDrawTool::anchorWorld() const
{
    if (!mDots.empty())
        return mDots.back();
    if (mRetopo && mAnchorPoint != kInvalid)
        return pointWorld(mAnchorPoint);
    return std::nullopt;
}

std::optional<std::pair<glm::dvec3, retopo::AngleSnap>> RetopoDrawTool::lineSnap(QPointF px, const ViewInfo& view) const
{
    std::optional<glm::dvec3> anchor = anchorWorld();
    glm::dvec3 hit;
    if (!anchor || !surfaceHit(px, view, hit))
        return std::nullopt;
    glm::dvec3 normal = -view.viewDir(*anchor);
    if (geo::BvhClosest c; mRefBvh.closestPoint(*anchor, c) && c.face < mRefFaceNormals.size())
        normal = mRefFaceNormals[c.face];
    glm::dmat3 frame = snapObjectSpace() ? retopo::rotationFrame(mRefWorld) : glm::dmat3(1.0);
    retopo::AngleSnap snap = retopo::angleSnap(*anchor, hit, normal, frame, snapAngle());
    snap.point = onSurfaceAlong(snap.point, snap.axis);
    return std::pair{*anchor, snap};
}

bool RetopoDrawTool::facesAway(const glm::dvec3& p, const ViewInfo& view, double slack) const
{
    geo::BvhClosest c;
    if (mRefBvh.empty() || !mRefBvh.closestPoint(p, c) || c.face >= mRefFaceNormals.size())
        return false;
    return glm::dot(mRefFaceNormals[c.face], view.viewDir(p)) > slack;
}

bool RetopoDrawTool::visible(const glm::dvec3& p, const ViewInfo& view) const { return xrayReference() || !behindReference(p, view); }

bool RetopoDrawTool::behindReference(const glm::dvec3& p, const ViewInfo& view) const
{
    if (mRefBvh.empty())
        return false;
    glm::dvec3 d = p - view.eye;
    double len = glm::length(d);
    // Slack so points on the surface aren't hidden by it, plus the drawOffset that lifts the retopo mesh's draw.
    double slack = view.unitsPerPixel(p) * 3.0 + mDrawOffset;
    return len > slack && mRefBvh.occluded(view.eye, d / len, len - slack);
}

std::vector<std::optional<QPointF>> RetopoDrawTool::projectPoints(const ViewInfo& view) const
{
    LILA_ZONE();

    if (!mRetopo)
        return {};
    // Moved points change every drag step, so only a still mesh is reused.
    const bool xray = xrayReference();
    ProjectedCache& c = mProjected;
    if (mMoved.empty() && c.moved == 0 && c.mesh == mRetopo && c.viewProj == view.viewProj() && c.width == view.width &&
        c.height == view.height && c.world == mRetopoWorld && c.xray == xray && c.drawOffset == mDrawOffset &&
        c.points.size() == mRetopo->pointCapacity())
        return c.points;
    std::vector<std::optional<QPointF>> out(mRetopo->pointCapacity());
    // Each point is an occlusion ray against the reference: thousands of them add up, so they run in parallel.
    tbb::parallel_for(tbb::blocked_range<Index>(0, mRetopo->pointCapacity(), 256), [&](const tbb::blocked_range<Index>& r) {
        for (Index p = r.begin(); p < r.end(); ++p)
            if (mRetopo->pointValid(p))
            {
                auto moved = mMoved.find(p);
                const glm::dvec3 w = moved != mMoved.end() ? moved->second : pointWorld(p);
                // Through an opening the far side can be in view without anything in front of it; it still doesn't count.
                if (xray || (!behindReference(w, view) && !facesAway(w, view, 0.1)))
                    out[p] = view.project(w);
            }
    });
    auto dots = std::make_shared<render::PointCloud>();
    for (Index p = 0; p < out.size(); ++p)
        if (mRetopo->pointValid(p))
        {
            auto moved = mMoved.find(p);
            const glm::dvec3 w = moved != mMoved.end() ? moved->second : pointWorld(p);
            if (dots->points.empty())
                dots->origin = w;
            dots->points.push_back({glm::vec3(w - dots->origin), out[p] ? uint32_t(render::PointDraw::Normal) : uint32_t(render::PointDraw::Hidden)});
        }
    c = {out, view.viewProj(), view.width, view.height, mRetopo, mRetopoWorld, xray, mDrawOffset, mMoved.size(), std::move(dots)};
    return out;
}

RetopoDrawTool::Hover RetopoDrawTool::pick(QPointF px, const ViewInfo& view, bool edgesOnly) const
{
    Hover h;
    double best = kPickRadiusPx;
    for (size_t i = 0; !edgesOnly && i < mDots.size(); ++i)
        if (auto s = view.project(mDots[i]); s && distPx(*s, px) < best)
        {
            best = distPx(*s, px);
            h.dot = int(i);
        }
    if (!mRetopo)
        return h;
    const geo::Mesh& m = *mRetopo;
    auto screen = projectPoints(view);
    const bool xray = xrayReference();
    bool bestInFront = h.dot >= 0;
    for (Index p = 0; !edgesOnly && p < m.pointCapacity(); ++p)
    {
        if (!screen[p] || distPx(*screen[p], px) >= kPickRadiusPx)
            continue;
        // With X-Ray Reference a point behind the surface is picked only when none in front of it is in reach.
        const bool inFront = !xray || !behindReference(pointWorld(p), view);
        if (inFront == bestInFront ? distPx(*screen[p], px) < best : inFront)
        {
            best = distPx(*screen[p], px);
            bestInFront = inFront;
            h.point = p;
            h.dot = -1;
        }
    }
    if (h.point != kInvalid || h.dot >= 0)
        return h;
    double bestEdge = kPickRadiusPx;
    for (Index e = 0; e < m.edgeCapacity(); ++e)
    {
        if (!m.edgeValid(e))
            continue;
        auto a = screen[m.edgePoint(e, 0)], b = screen[m.edgePoint(e, 1)];
        if (!a || !b)
            continue;
        double d = segmentDistPx(px, *a, *b);
        if (d < bestEdge)
        {
            bestEdge = d;
            h.edge = e;
        }
    }
    // The face under the cursor, nearest first, by ray against its fan triangles.
    glm::dvec3 o, d;
    view.ray(px, o, d);
    double bestT = std::numeric_limits<double>::max();
    for (Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        std::vector<Index> pts = m.facePoints(f);
        // Fans from two corners: a bent quad split along one diagonal leaves a sliver of itself uncovered, which the
        // other split covers.
        for (size_t start = 0; start < std::min<size_t>(2, pts.size()); ++start)
        for (size_t k = 1; k + 1 < pts.size(); ++k)
        {
            glm::dvec3 a = pointWorld(pts[start]);
            glm::dvec3 b = pointWorld(pts[(start + k) % pts.size()]), c = pointWorld(pts[(start + k + 1) % pts.size()]);
            glm::dvec3 e1 = b - a, e2 = c - a, pv = glm::cross(d, e2);
            double det = glm::dot(e1, pv);
            if (std::abs(det) < 1e-18)
                continue;
            glm::dvec3 tv = o - a;
            double u = glm::dot(tv, pv) / det;
            glm::dvec3 qv = glm::cross(tv, e1);
            double v = glm::dot(d, qv) / det, t = glm::dot(e2, qv) / det;
            if (u >= 0.0 && v >= 0.0 && u + v <= 1.0 && t > 0.0 && t < bestT && (xray || !facesAway(o + d * t, view)))
            {
                bestT = t;
                h.face = f;
            }
        }
    }
    // Faces behind the reference surface don't count, unless it is drawn see-through.
    if (h.face != kInvalid && !xray && faceHiddenAt(h.face, px, bestT, view))
        h.face = kInvalid;
    return h;
}

bool RetopoDrawTool::faceHiddenAt(Index f, QPointF px, double t, const ViewInfo& view) const
{
    glm::dvec3 hit;
    if (!surfaceHit(px, view, hit))
        return false;
    glm::dvec3 o, d;
    view.ray(px, o, d);
    const double depth = t - glm::length(hit - o);
    if (depth <= view.unitsPerPixel(hit) * 4.0 + mDrawOffset)
        return false;
    // A flat face spanning a curved surface sinks below it between its corners, so a face whose corners
    // all show stays pickable unless the surface in front of it is deeper than half the face's width.
    const std::vector<Index> pts = mRetopo->facePoints(f);
    double size = 0.0;
    bool cornersVisible = true;
    for (size_t k = 0; k < pts.size(); ++k)
    {
        const glm::dvec3 a = pointWorld(pts[k]);
        size = std::max(size, glm::length(pointWorld(pts[(k + 1) % pts.size()]) - a));
        cornersVisible = cornersVisible && !behindReference(a, view);
    }
    return !cornersVisible || depth > size * 0.5;
}

bool RetopoDrawTool::run(const char* command, const json& call, json* result)
{
    try
    {
        json r = ops::execute(command, call, CallSource::UI);
        if (result)
            *result = std::move(r);
        return true;
    }
    catch (const CommandError& e)
    {
        log::error("{}", e.what());
        return false;
    }
}

json RetopoDrawTool::targetCall(json flags) const
{
    flags["mesh"] = mRetopoName;
    if (scene::Node* ref = scene::Graph::current().node(mReference))
        flags["reference"] = ref->path();
    flags["create"] = true;
    return flags;
}

bool RetopoDrawTool::setDots(const std::vector<glm::dvec3>& dots)
{
    json name;
    if (!run("retopoDrawSetDots", targetCall({{"dots", vecListJson(dots)}}), &name))
        return false;
    if (name.is_string())
        mRetopoName = name.get<std::string>();
    refresh();
    return true;
}

void RetopoDrawTool::placeDot(QPointF px, const ViewInfo& view)
{
    glm::dvec3 hit;
    if (!surfaceHit(px, view, hit))
        return;
    // Too close to an existing vertex or dot: that one is already there to use.
    Hover h = pick(px, view);
    if (h.point != kInvalid || h.dot >= 0)
        return;
    if (auto s = symmetrySnap(hit, view.unitsPerPixel(hit) * kWeldRadius))
        hit = onSurface(*s);
    std::vector<glm::dvec3> dots = mDots;
    dots.push_back(hit);
    setDots(dots);
}

std::optional<glm::dvec3> RetopoDrawTool::symmetrySnap(const glm::dvec3& world, double tolerance) const
{
    if (!mSymmetry)
        return std::nullopt;
    const glm::dvec3 local(glm::inverse(mRetopoWorld) * glm::dvec4(world, 1.0));
    // World tolerance in object units: the matrix's average scale.
    const double scale = std::cbrt(std::abs(glm::determinant(glm::dmat3(mRetopoWorld))));
    const glm::dvec3 snapped = mSymmetry->snap(local, tolerance / std::max(scale, 1e-12));
    if (snapped == local)
        return std::nullopt;
    return glm::dvec3(mRetopoWorld * glm::dvec4(snapped, 1.0));
}

std::optional<glm::dvec3> RetopoDrawTool::mirrorMeet(const glm::dvec3& world, double tolerance) const
{
    for (size_t k = 0; const glm::dvec3& image : symmetryImages(world))
    {
        if (glm::length(image - world) <= tolerance * 2.0)
        {
            // The reference may not be quite symmetric, so the surface point is centred on the plane again.
            const glm::dvec3 on = onSurface((world + image) * 0.5);
            return (on + symmetryImages(on)[k]) * 0.5;
        }
        ++k;
    }
    return std::nullopt;
}

std::optional<glm::dvec3> RetopoDrawTool::mirrorStop(const glm::dvec3& world, const ViewInfo& view) const
{
    const std::vector<glm::dvec3> images = symmetryImages(world);
    if (images.empty())
        return std::nullopt;
    // Half way to the image can be deep inside the reference; the surface in view is along the plane toward the camera.
    const glm::dvec3 mid = (world + images[0]) * 0.5, across = images[0] - world;
    glm::dvec3 axis = view.viewDir(mid);
    if (glm::length(across) > 1e-12)
        axis -= glm::normalize(across) * glm::dot(axis, glm::normalize(across));
    const glm::dvec3 on = glm::length(axis) > 1e-3 ? onSurfaceAlong(mid, glm::normalize(axis)) : onSurface(mid);
    return (on + symmetryImages(on)[0]) * 0.5;
}

double RetopoDrawTool::partnerTolerance() const
{
    const double scale = std::cbrt(std::abs(glm::determinant(glm::dmat3(mRetopoWorld))));
    // As retopoDrawMove pairs points.
    return mRetopo ? std::max(1e-4, glm::length(mRetopo->bounds().size()) * 1e-5) * scale : 0.0;
}

std::vector<Index> RetopoDrawTool::symmetryPartners(Index point) const
{
    std::vector<Index> out;
    if (!mRetopo || !mRetopo->pointValid(point))
        return out;
    const double tolerance = partnerTolerance();
    for (const glm::dvec3& image : symmetryImages(pointWorld(point)))
    {
        double best = tolerance;
        Index at = kInvalid;
        for (Index q = 0; q < mRetopo->pointCapacity(); ++q)
            if (mRetopo->pointValid(q) && glm::length(pointWorld(q) - image) <= best)
            {
                best = glm::length(pointWorld(q) - image);
                at = q;
            }
        if (at != kInvalid && at != point && std::ranges::find(out, at) == out.end())
            out.push_back(at);
    }
    return out;
}

std::vector<glm::dvec3> RetopoDrawTool::symmetryImages(const glm::dvec3& world) const
{
    std::vector<glm::dvec3> out;
    if (!mSymmetry)
        return out;
    const glm::dvec3 local(glm::inverse(mRetopoWorld) * glm::dvec4(world, 1.0));
    for (int g = 1; g < mSymmetry->order(); ++g)
        out.push_back(glm::dvec3(mRetopoWorld * glm::dvec4(mSymmetry->apply(g, local), 1.0)));
    return out;
}

void RetopoDrawTool::placeSnappedDot(QPointF px, const ViewInfo& view)
{
    auto snap = lineSnap(px, view);
    if (!snap)
    {
        placeDot(px, view);
        return;
    }
    glm::dvec3 at = snap->second.point;
    if (auto s = view.project(at))
        if (Hover h = pick(*s, view); h.point != kInvalid || h.dot >= 0)
            return;
    if (auto s = symmetrySnap(at, view.unitsPerPixel(at) * kWeldRadius))
        at = onSurface(*s);
    std::vector<glm::dvec3> dots = mDots;
    dots.push_back(at);
    setDots(dots);
}

std::optional<RetopoDrawTool::Fill> RetopoDrawTool::findFill(QPointF px, const ViewInfo& view) const
{
    // Over an existing face there is nothing to fill.
    if (mRetopo && pick(px, view).face != kInvalid)
        return std::nullopt;
    struct Candidate
    {
        QPointF screen;
        glm::dvec3 world;
        int dot;
        Index point = kInvalid;
    };
    std::vector<Candidate> cands;
    for (size_t i = 0; i < mDots.size(); ++i)
        if (auto s = view.project(mDots[i]))
            cands.push_back({*s, mDots[i], int(i)});
    if (mRetopo)
    {
        auto screen = projectPoints(view);
        for (Index p = 0; p < mRetopo->pointCapacity(); ++p)
            if (screen[p] && fillCorner(*mRetopo, p))
                cands.push_back({*screen[p], pointWorld(p), -1, p});
    }
    std::vector<QPointF> screen;
    for (const Candidate& c : cands)
        screen.push_back(c.screen);
    // With X-Ray Reference the far side is in view too, and covers nothing on this side.
    std::vector<std::optional<QPointF>> front;
    if (mRetopo)
    {
        front = projectPoints(view);
        for (Index p = 0; xrayReference() && p < front.size(); ++p)
            if (front[p] && behindReference(pointWorld(p), view))
                front[p].reset();
    }
    std::vector<int> best = smallestFillAround(px, screen, [&](const std::vector<int>& order) {
        if (!mRetopo)
            return true;
        std::vector<Index> points;
        std::vector<QPointF> poly;
        for (int i : order)
        {
            points.push_back(cands[i].point);
            poly.push_back(cands[i].screen);
        }
        return !fillOverlaps(*mRetopo, front, points, poly);
    });
    if (best.empty())
        return std::nullopt;
    Fill fill;
    for (int i : best)
    {
        fill.points.push_back(cands[i].world);
        if (cands[i].dot >= 0)
            fill.dots.push_back(cands[i].dot);
    }
    return fill;
}

void RetopoDrawTool::fillAt(QPointF px, const ViewInfo& view)
{
    std::optional<Fill> fill = findFill(px, view);
    if (!fill)
        return;
    std::vector<glm::dvec3> remaining;
    for (int i = 0; i < int(mDots.size()); ++i)
        if (std::find(fill->dots.begin(), fill->dots.end(), i) == fill->dots.end())
            remaining.push_back(mDots[i]);
    double weld = view.unitsPerPixel(fill->points[0]) * 0.5;
    // The face and the dots it used up are one undo step.
    UndoChunk chunk("Retopo Draw Fill");
    json name;
    if (!run("retopoDrawAddFace", targetCall({{"points", vecListJson(fill->points)}, {"weld", weld}}), &name))
        return;
    if (name.is_string())
        mRetopoName = name.get<std::string>();
    if (remaining.size() != mDots.size())
        setDots(remaining);
    refresh();
}

void RetopoDrawTool::deleteAt(QPointF px, const ViewInfo& view)
{
    const std::vector<Index> edges = deleteEdgesAt(px, view);
    const bool loop = (mMods & Qt::ShiftModifier) && (mMods & Qt::AltModifier);
    if (loop || !edges.empty())
    {
        if (!edges.empty())
            run("retopoDrawDelete", loop ? json{{"mesh", mRetopoName}, {"loopEdge", edges.front()}} : json{{"mesh", mRetopoName}, {"edges", edges}});
        refresh();
        return;
    }
    Hover h = pick(px, view);
    if (h.dot >= 0)
    {
        std::vector<glm::dvec3> dots = mDots;
        dots.erase(dots.begin() + h.dot);
        setDots(dots);
        return;
    }
    mDeletedCorners.clear();
    if (h.point != kInvalid)
        run("retopoDrawDelete", {{"mesh", mRetopoName}, {"points", {h.point}}});
    else if (h.face != kInvalid)
    {
        for (Index p : mRetopo->facePoints(h.face))
            mDeletedCorners.push_back(pointWorld(p));
        run("retopoDrawDelete", {{"mesh", mRetopoName}, {"faces", {h.face}}});
    }
    refresh();
}

void RetopoDrawTool::deletePiece()
{
    refresh();
    if (!mRetopo || mDeletedCorners.empty())
        return;
    const geo::Mesh& m = *mRetopo;
    // The faces left round the hole the first click made, then everything joined to them.
    std::vector<uint8_t> in(m.faceCapacity(), 0);
    std::vector<Index> stack;
    for (Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p) && std::any_of(mDeletedCorners.begin(), mDeletedCorners.end(),
                                           [&](const glm::dvec3& c) { return glm::length(pointWorld(p) - c) < 1e-6; }))
            m.forEachPointEdge(p, [&](Index e) { m.forEachEdgeCorner(e, [&](Index c) { stack.push_back(m.cornerFace(c)); }); });
    std::vector<Index> faces;
    while (!stack.empty())
    {
        const Index f = stack.back();
        stack.pop_back();
        if (f >= in.size() || in[f] || !m.faceValid(f))
            continue;
        in[f] = 1;
        faces.push_back(f);
        m.forEachFaceCorner(f, [&](Index c) {
            if (Index g = m.oppositeFace(m.cornerEdge(c), f); g != kInvalid && !in[g])
                stack.push_back(g);
        });
    }
    mDeletedCorners.clear();
    if (!faces.empty())
        run("retopoDrawDelete", {{"mesh", mRetopoName}, {"faces", faces}});
    refresh();
}

glm::dvec3 RetopoDrawTool::relaxedBorderPoint(Index p, double distance) const
{
    auto at = [&](Index q) { return mMoved.contains(q) ? mMoved.at(q) : pointWorld(q); };
    std::vector<glm::dvec3> sides;
    mRetopo->forEachPointEdge(p, [&](Index e) {
        if (mRetopo->isBoundaryEdge(e))
            sides.push_back(at(mRetopo->edgeOtherPoint(e, p)));
    });
    const glm::dvec3 x = at(p);
    if (sides.size() != 2)
        return x;
    const glm::dvec3 a = x - sides[0], b = sides[1] - x;
    // Corners (over 45 degrees) hold the outline's shape.
    if (glm::dot(a, b) < 0.7071 * glm::length(a) * glm::length(b))
        return x;
    const double falloff = 1.0 - distance / mBrush;
    const glm::dvec3 want = glm::mix(x, (sides[0] + sides[1]) * 0.5, 0.35 * falloff * (2.0 - falloff));
    auto onSide = [&](const glm::dvec3& end) {
        const glm::dvec3 d = end - x;
        const double len2 = glm::dot(d, d);
        return len2 > 0.0 ? x + d * std::clamp(glm::dot(want - x, d) / len2, 0.0, 1.0) : x;
    };
    const glm::dvec3 p0 = onSide(sides[0]), p1 = onSide(sides[1]);
    return glm::length(p0 - want) < glm::length(p1 - want) ? p0 : p1;
}

void RetopoDrawTool::relaxStep(QPointF px, const ViewInfo& view)
{
    if (!mRetopo)
        return;
    const geo::Mesh& m = *mRetopo;
    auto screen = projectPoints(view);
    auto at = [&](Index p) { return mMoved.contains(p) ? mMoved.at(p) : pointWorld(p); };
    std::map<Index, glm::dvec3> next;
    for (Index p = 0; p < m.pointCapacity(); ++p)
    {
        if (!screen[p])
            continue;
        double d = distPx(*screen[p], px);
        if (d > mBrush)
            continue;
        if (m.isBoundaryPoint(p))
        {
            next[p] = onSurface(relaxedBorderPoint(p, d));
            continue;
        }
        glm::dvec3 avg(0.0);
        int count = 0;
        m.forEachPointEdge(p, [&](Index e) {
            avg += at(m.edgeOtherPoint(e, p));
            ++count;
        });
        if (count == 0)
            continue;
        double falloff = 1.0 - d / mBrush;
        glm::dvec3 target = glm::mix(at(p), avg / double(count), 0.35 * falloff * (2.0 - falloff));
        next[p] = onSurface(target);
    }
    for (auto& [p, pos] : next)
        mMoved[p] = pos;
}

double RetopoDrawTool::edgeFraction(Index edge, QPointF px, const ViewInfo& view) const
{
    auto a = view.project(pointWorld(mRetopo->edgePoint(edge, 0))), b = view.project(pointWorld(mRetopo->edgePoint(edge, 1)));
    if (!a || !b)
        return 0.5;
    double t = 0.5;
    segmentDistPx(px, *a, *b, &t);
    return std::clamp(t, 0.05, 0.95);
}

void RetopoDrawTool::loopPreview(Index edge, double fraction, std::vector<std::pair<glm::dvec3, glm::dvec3>>& out) const
{
    // Walk the ring both ways, carrying which end of each edge is the "start" side so the fraction lines up.
    const geo::Mesh& m = *mRetopo;
    auto point = [&](Index e, Index startPoint) {
        Index other = m.edgeOtherPoint(e, startPoint);
        return glm::mix(pointWorld(startPoint), pointWorld(other), fraction);
    };
    std::vector<Index> seenFaces;
    for (int dir = 0; dir < 2; ++dir)
    {
        Index e = edge, start = m.edgePoint(edge, 0);
        std::vector<Index> faces;
        m.forEachEdgeCorner(e, [&](Index c) { faces.push_back(m.cornerFace(c)); });
        if (size_t(dir) >= faces.size())
            break;
        Index f = faces[dir];
        for (int guard = 0; guard < 100000 && f != kInvalid; ++guard)
        {
            if (std::find(seenFaces.begin(), seenFaces.end(), f) != seenFaces.end())
                break;
            seenFaces.push_back(f);
            Index opp = geo::quadOppositeEdge(m, e, f);
            if (opp == kInvalid)
                break;
            // The start side continues along the quad's side edge from start.
            Index next = kInvalid;
            m.forEachFaceCorner(f, [&](Index c) {
                Index a = m.cornerPoint(c), b = m.cornerNextPoint(c);
                if (m.cornerEdge(c) == e || m.cornerEdge(c) == opp)
                    return;
                if (a == start)
                    next = b;
                else if (b == start)
                    next = a;
            });
            if (next == kInvalid)
                break;
            out.push_back({point(e, start), point(opp, next)});
            Index nf = m.oppositeFace(opp, f);
            e = opp;
            start = next;
            f = nf;
        }
    }
}

retopo::BorderRun RetopoDrawTool::extrudeRun(Index edge, bool wholeLoop) const
{
    if (!mRetopo || edge == kInvalid || !mRetopo->edgeValid(edge) || !mRetopo->isBoundaryEdge(edge))
        return {};
    return retopo::walkBorder(*mRetopo, edge, wholeLoop ? 180.0 : extrudeAngle());
}

void RetopoDrawTool::beginRunExtrude(Index edge, bool wholeLoop)
{
    mDrag = Drag::ExtendRun;
    mDragEdge = edge;
    mRun = extrudeRun(edge, wholeLoop);
    const geo::Mesh& m = *mRetopo;
    const size_t n = mRun.points.size();
    // Each edge's outward direction: in its face's plane, perpendicular to the edge, away from the face.
    std::vector<glm::dvec3> edgeOut(mRun.edges.size(), glm::dvec3(0.0));
    for (size_t i = 0; i < mRun.edges.size(); ++i)
    {
        glm::dvec3 a = pointWorld(mRun.points[i]), b = pointWorld(mRun.points[(i + 1) % n]);
        Index face = kInvalid;
        m.forEachEdgeCorner(mRun.edges[i], [&](Index c) { face = m.cornerFace(c); });
        if (face == kInvalid)
            continue;
        std::vector<Index> pts = m.facePoints(face);
        glm::dvec3 centre(0.0), normal(0.0);
        for (size_t k = 0; k < pts.size(); ++k)
        {
            glm::dvec3 p = pointWorld(pts[k]), q = pointWorld(pts[(k + 1) % pts.size()]);
            centre += p / double(pts.size());
            normal += glm::cross(p, q);
        }
        glm::dvec3 out = glm::cross(b - a, normal);
        if (glm::dot(out, centre - (a + b) * 0.5) > 0.0)
            out = -out;
        if (double len = glm::length(out); len > 0.0)
            edgeOut[i] = out / len;
        if (mRun.edges[i] == edge)
            mRunPull = edgeOut[i];
    }
    mRunOut.assign(n, glm::dvec3(0.0));
    for (size_t j = 0; j < n; ++j)
    {
        std::vector<size_t> adjacent;
        if (j < mRun.edges.size())
            adjacent.push_back(j);
        if (j > 0 || mRun.closed)
            adjacent.push_back((j + mRun.edges.size() - 1) % mRun.edges.size());
        glm::dvec3 sum(0.0);
        for (size_t i : adjacent)
            sum += edgeOut[i];
        double len = glm::length(sum);
        if (len <= 0.0)
            continue;
        glm::dvec3 dir = sum / len;
        // Longer at corners so the strip keeps its width there.
        mRunOut[j] = dir / std::max(0.5, glm::dot(dir, edgeOut[adjacent[0]]));
    }
    mRunTo.clear();
    for (Index p : mRun.points)
        mRunTo.push_back(pointWorld(p));
}

void RetopoDrawTool::updateRunExtrude(QPointF px, const ViewInfo& view)
{
    glm::dvec3 hit;
    if (!surfaceHit(px, view, hit))
        return;
    double dist = std::max(0.0, glm::dot(hit - mDragStartHit, mRunPull));
    for (size_t j = 0; j < mRun.points.size(); ++j)
        mRunTo[j] = onSurface(pointWorld(mRun.points[j]) + mRunOut[j] * dist);
}

void RetopoDrawTool::drawRun(render::FrameState& s, const retopo::BorderRun& run) const
{
    for (size_t i = 0; i < run.edges.size(); ++i)
    {
        s.linesOnTop.push_back({glm::dvec3(pointWorld(run.points[i])), kHotLinear});
        s.linesOnTop.push_back({glm::dvec3(pointWorld(run.points[(i + 1) % run.points.size()])), kHotLinear});
    }
}

bool RetopoDrawTool::mousePress(QMouseEvent* e, const ViewInfo& view)
{
    refresh();
    mPressPx = e->position();
    mCursor = e->position();
    mCursorView = view.camera;
    mMods = e->modifiers();
    mMoved.clear();
    mDotTo.reset();
    Hover h = pick(e->position(), view);
    const bool shift = mMods & Qt::ShiftModifier, ctrl = mMods & Qt::ControlModifier;

    mPressHover = {};
    if (e->button() == Qt::MiddleButton)
    {
        if (ctrl && shift)
        {
            pickSessionReference(e->position(), view);
            return true;
        }
        if (ctrl)
            return beginMove({.edge = h.edge}, true, e->position(), view);
        if (h.point != kInvalid)
        {
            mDrag = Drag::Tweak;
            mDragPoint = h.point;
        }
        else if (h.dot >= 0)
        {
            mDrag = Drag::DotMove;
            mDragDot = h.dot;
        }
        else
            return beginMove(h, false, e->position(), view);
        return true;
    }
    if (e->button() != Qt::LeftButton)
        return false;
    if (ctrl && (mMods & (Qt::AltModifier | Qt::ShiftModifier)) && !mTabDown)
        mDrag = e->type() == QEvent::MouseButtonDblClick && !mDeletedCorners.empty() ? Drag::DeletePiece : Drag::DeleteClick;
    else if (mTabDown)
    {
        if (h.edge == kInvalid || !mRetopo->isBoundaryEdge(h.edge))
            return true;
        if (shift || ctrl)
        {
            beginRunExtrude(h.edge, shift);
            surfaceHit(e->position(), view, mDragStartHit);
            return true;
        }
        mDrag = Drag::Extend;
        mDragEdge = h.edge;
        surfaceHit(e->position(), view, mDragStartHit);
        mExtendTo = {pointWorld(mRetopo->edgePoint(h.edge, 0)), pointWorld(mRetopo->edgePoint(h.edge, 1))};
    }
    else if (ctrl)
    {
        if (h.edge == kInvalid)
            return true;
        mDrag = Drag::Loop;
        mDragEdge = h.edge;
        mLoopFraction = edgeFraction(h.edge, e->position(), view);
    }
    else if (shift)
        mDrag = Drag::FillClick;
    else if (h.point != kInvalid)
    {
        mDrag = Drag::Tweak;
        mDragPoint = h.point;
    }
    else if (h.dot >= 0)
    {
        mDrag = Drag::DotMove;
        mDragDot = h.dot;
    }
    else
    {
        mDrag = Drag::DotClick;
        mPressHover = h;
    }
    return true;
}

glm::dvec3 RetopoDrawTool::viewPlaneHit(QPointF px, const ViewInfo& view, const glm::dvec3& at)
{
    glm::dvec3 o, d;
    view.ray(px, o, d);
    glm::dvec3 n = view.viewDir(at);
    double denom = glm::dot(d, n);
    return std::abs(denom) < 1e-12 ? at : o + d * (glm::dot(at - o, n) / denom);
}

bool RetopoDrawTool::beginMove(const Hover& h, bool loop, QPointF px, const ViewInfo& view)
{
    if (!mRetopo)
        return false;
    const geo::Mesh& m = *mRetopo;
    mMovePoints.clear();
    mMoveEdges.clear();
    if (h.edge != kInvalid && m.edgeValid(h.edge))
        mMoveEdges = loop ? geo::edgeLoop(m, h.edge) : std::vector<Index>{h.edge};
    else if (!loop && h.face != kInvalid && m.faceValid(h.face))
        m.forEachFaceCorner(h.face, [&](Index c) { mMoveEdges.push_back(m.cornerEdge(c)); });
    if (mMoveEdges.empty())
        return false;
    if (h.edge != kInvalid)
        mMovePoints = {m.edgePoint(h.edge, 0), m.edgePoint(h.edge, 1)};
    for (Index p : geo::pointsOfEdges(m, mMoveEdges))
        if (std::find(mMovePoints.begin(), mMovePoints.end(), p) == mMovePoints.end())
            mMovePoints.push_back(p);
    mMoveCentre = glm::dvec3(0.0);
    for (Index p : mMovePoints)
        mMoveCentre += pointWorld(p) / double(mMovePoints.size());
    mMoveOnSurface = surfaceHit(px, view, mDragStartHit);
    if (!mMoveOnSurface)
        mDragStartHit = viewPlaneHit(px, view, mMoveCentre);
    mDrag = Drag::Move;
    return true;
}

void RetopoDrawTool::updateMove(QPointF px, const ViewInfo& view)
{
    glm::dvec3 hit;
    if (!mMoveOnSurface)
        hit = viewPlaneHit(px, view, mMoveCentre);
    else if (!surfaceHit(px, view, hit))
        return;
    glm::dvec3 offset = hit - mDragStartHit;
    for (Index p : mMovePoints)
        mMoved[p] = onSurface(pointWorld(p) + offset);
}

bool RetopoDrawTool::mouseMove(QMouseEvent* e, const ViewInfo& view)
{
    mCursor = e->position();
    mCursorView = view.camera;
    mMods = e->modifiers();
    if (mDrag == Drag::None)
    {
        refresh();
        mHover = pick(e->position(), view);
        if (mHover.point != kInvalid && !(mMods & Qt::ShiftModifier))
            mAnchorPoint = mHover.point;
        if (mMods & Qt::ControlModifier && mHover.edge != kInvalid)
            mLoopFraction = edgeFraction(mHover.edge, e->position(), view);
        viewportTools::requestRedraw();
        return true;
    }
    const bool moved = distPx(e->position(), mPressPx) > 4.0;
    switch (mDrag)
    {
    case Drag::FillClick:
        if (moved)
            mDrag = Drag::Relax;
        break;
    case Drag::Relax: relaxStep(e->position(), view); break;
    case Drag::DotClick:
        if (moved && beginMove(mPressHover, false, mPressPx, view))
            updateMove(e->position(), view);
        break;
    case Drag::Move: updateMove(e->position(), view); break;
    case Drag::Tweak:
    {
        glm::dvec3 hit;
        if (!surfaceHit(e->position(), view, hit))
            break;
        mMoved.clear();
        mMergeTarget = kInvalid;
        mPlaneSnap = false;
        // The point's mirror images follow it, so they are no merge targets: the two meet at the plane instead.
        const std::vector<Index> partners = symmetryPartners(mDragPoint);
        const glm::dvec3 start = pointWorld(mDragPoint);
        const std::vector<glm::dvec3> from = symmetryImages(start);
        // Past the mirror plane the two halves would fold over each other, so the point stops on it.
        auto across = [&](const glm::dvec3& w) {
            return !partners.empty() && !mSymmetry->isRadial() && glm::length(w - from[0]) + partnerTolerance() < glm::length(w - start);
        };
        auto screen = projectPoints(view);
        double best = kWeldRadius;
        for (Index p = 0; p < screen.size(); ++p)
            if (p != mDragPoint && screen[p] && std::ranges::find(partners, p) == partners.end() && distPx(*screen[p], e->position()) < best &&
                !across(pointWorld(p)))
            {
                best = distPx(*screen[p], e->position());
                mMergeTarget = p;
            }
        glm::dvec3 to = mMergeTarget != kInvalid ? pointWorld(mMergeTarget) : hit;
        if (mMergeTarget == kInvalid)
            if (auto s = across(hit) ? mirrorStop(hit, view) : mirrorMeet(hit, view.unitsPerPixel(hit) * kWeldRadius))
            {
                to = *s;
                mPlaneSnap = !partners.empty();
            }
        mMoved[mDragPoint] = to;
        const std::vector<glm::dvec3> images = symmetryImages(to);
        for (Index q : partners)
            for (size_t k = 0; k < images.size(); ++k)
                if (glm::length(from[k] - pointWorld(q)) <= partnerTolerance())
                    mMoved[q] = images[k];
        break;
    }
    case Drag::DotMove:
    {
        glm::dvec3 hit;
        if (moved && surfaceHit(e->position(), view, hit))
            mDotTo = hit;
        break;
    }
    case Drag::Loop:
    {
        // Follow the cursor onto whichever edge of the ring it is over.
        Hover h = pick(e->position(), view);
        if (h.edge != kInvalid)
            mDragEdge = h.edge;
        mLoopFraction = edgeFraction(mDragEdge, e->position(), view);
        if (mMods & Qt::ShiftModifier)
            mLoopFraction = std::clamp(std::round(mLoopFraction / snapStepFraction()) * snapStepFraction(), 0.05, 0.95);
        break;
    }
    case Drag::Extend:
    {
        glm::dvec3 hit;
        if (surfaceHit(e->position(), view, hit))
        {
            glm::dvec3 offset = hit - mDragStartHit;
            mExtendTo = {onSurface(pointWorld(mRetopo->edgePoint(mDragEdge, 0)) + offset),
                         onSurface(pointWorld(mRetopo->edgePoint(mDragEdge, 1)) + offset)};
        }
        break;
    }
    case Drag::ExtendRun: updateRunExtrude(e->position(), view); break;
    default: break;
    }
    viewportTools::requestRedraw();
    return true;
}

bool RetopoDrawTool::mouseRelease(QMouseEvent* e, const ViewInfo& view)
{
    mCursor = e->position();
    commitDrag(view);
    mDrag = Drag::None;
    mMoved.clear();
    mDotTo.reset();
    mDragDot = -1;
    mMergeTarget = kInvalid;
    mPlaneSnap = false;
    mMovePoints.clear();
    mMoveEdges.clear();
    refresh();
    mHover = pick(e->position(), view);
    return true;
}

void RetopoDrawTool::commitDrag(const ViewInfo& view)
{
    switch (mDrag)
    {
    case Drag::DotClick: placeDot(mCursor, view); break;
    case Drag::FillClick:
        if (findFill(mCursor, view))
            fillAt(mCursor, view);
        else
            placeSnappedDot(mCursor, view);
        break;
    case Drag::DeleteClick: deleteAt(mCursor, view); break;
    case Drag::DeletePiece: deletePiece(); break;
    case Drag::DotMove:
        if (mDotTo && mDragDot >= 0 && mDragDot < int(mDots.size()))
        {
            glm::dvec3 to = *mDotTo;
            if (auto s = symmetrySnap(to, view.unitsPerPixel(to) * kWeldRadius))
                to = onSurface(*s);
            std::vector<glm::dvec3> dots = mDots;
            dots[mDragDot] = to;
            setDots(dots);
        }
        break;
    case Drag::Loop:
        if (mRetopo && mRetopo->edgeValid(mDragEdge))
            run("retopoDrawInsertLoop", {{"mesh", mRetopoName}, {"edge", mDragEdge}, {"fraction", mLoopFraction}});
        break;
    case Drag::Extend:
        if (distPx(mCursor, mPressPx) > 4.0 && mRetopo && mRetopo->edgeValid(mDragEdge))
        {
            Index a = mRetopo->edgePoint(mDragEdge, 0), b = mRetopo->edgePoint(mDragEdge, 1);
            double weld = view.unitsPerPixel(pointWorld(a)) * 0.5;
            run("retopoDrawAddFace", targetCall({{"points", {vecJson(pointWorld(a)), vecJson(pointWorld(b)), vecJson(mExtendTo[1]), vecJson(mExtendTo[0])}},
                                               {"weld", weld}}));
        }
        break;
    case Drag::ExtendRun:
        if (distPx(mCursor, mPressPx) > 4.0 && mRetopo && mRunTo.size() == mRun.points.size())
        {
            json faces = json::array();
            for (size_t i = 0; i < mRun.edges.size(); ++i)
            {
                size_t j = (i + 1) % mRun.points.size();
                faces.push_back({vecJson(pointWorld(mRun.points[i])), vecJson(pointWorld(mRun.points[j])), vecJson(mRunTo[j]), vecJson(mRunTo[i])});
            }
            double weld = view.unitsPerPixel(pointWorld(mRun.points[0])) * 0.5;
            run("retopoDrawAddFace", targetCall({{"faces", faces}, {"weld", weld}}));
        }
        break;
    case Drag::Tweak:
    case Drag::Move:
    case Drag::Relax:
        if (!mMoved.empty())
        {
            json points = json::array(), positions = json::array();
            auto add = [&](Index p) {
                points.push_back(p);
                positions.push_back(vecJson(mMoved.at(p)));
            };
            if (mDrag == Drag::Move)
                std::ranges::for_each(mMovePoints, add);
            else if (mDrag == Drag::Tweak)
                add(mDragPoint);
            else
                for (auto& [p, pos] : mMoved)
                    add(p);
            double weld = 0.0;
            // Dropped onto another vertex: mouseMove already snapped to it, and the command welds them.
            if (mDrag == Drag::Tweak && mMergeTarget != kInvalid && mRetopo->pointValid(mMergeTarget))
                weld = view.unitsPerPixel(pointWorld(mMergeTarget)) * 0.5;
            else if (mDrag == Drag::Tweak && mPlaneSnap)
                weld = view.unitsPerPixel(mMoved.at(mDragPoint)) * 0.5;
            run("retopoDrawMove", {{"mesh", mRetopoName}, {"points", points}, {"positions", positions}, {"weld", weld}});
        }
        break;
    default: break;
    }
}

bool RetopoDrawTool::wheel(QWheelEvent* e, const ViewInfo& view)
{
    if (mTabDown && (e->modifiers() & Qt::ControlModifier))
    {
        // 5 degrees a notch.
        setExtrudeAngle(extrudeAngle() + 5.0 * e->angleDelta().y() / 120.0);
        if (mDrag == Drag::ExtendRun && !(e->modifiers() & Qt::ShiftModifier) && mRetopo && mRetopo->edgeValid(mDragEdge))
        {
            beginRunExtrude(mDragEdge, false);
            updateRunExtrude(mCursor, view);
        }
        return true;
    }
    if (!(e->modifiers() & Qt::ShiftModifier))
        return false;
    // Shift turns the wheel's vertical delta horizontal on some platforms.
    int delta = e->angleDelta().y() != 0 ? e->angleDelta().y() : e->angleDelta().x();
    mBrush = std::clamp(mBrush * std::pow(1.1, delta / 120.0), 10.0, 400.0);
    viewportTools::requestRedraw();
    return true;
}

bool RetopoDrawTool::keyPress(QKeyEvent* e, const ViewInfo&)
{
    if (e->key() == Qt::Key_Escape)
    {
        QTimer::singleShot(0, [] { viewportTools::set(nullptr); });
        return true;
    }
    if (e->key() == Qt::Key_Backspace && !mDots.empty())
    {
        std::vector<glm::dvec3> dots = mDots;
        dots.pop_back();
        setDots(dots);
        return true;
    }
    return false;
}

void RetopoDrawTool::removeOwnDraw(render::FrameState& s) const
{
    // The retopo mesh is drawn here, see-through; drop the viewport's opaque draw of it.
    if (!mRetopo)
        return;
    scene::Node* n = findNode(mRetopoName);
    if (!n)
        return;
    scene::MeshPtr out = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    if (!out)
        return;
    geo::Bounds b = out->bounds();
    const glm::dmat4 world(mRetopoWorld);
    float tol = float(std::max(1e-4, glm::length(b.size()) * 1e-4));
    std::erase_if(s.meshes.edit(), [&](const render::MeshDraw& d) {
        // A draw that names its node is matched by it: a reference with the same bounds and placement must stay.
        if (d.node != 0)
            return d.node == uint64_t(n->id());
        if (!d.mesh || d.world != world)
            return false;
        return glm::length(d.mesh->boundsMin - glm::vec3(b.min)) < tol && glm::length(d.mesh->boundsMax - glm::vec3(b.max)) < tol;
    });
}

void RetopoDrawTool::draw(render::FrameState& s, OverlayPainter& p, const ViewInfo& view)
{
    LILA_ZONE();

    refresh();
    removeOwnDraw(s);
    applyReferenceDisplay(s, mReference);
    const RetopoOverlayOffset offset(s, view, mRetopoName);
    if (mDrag == Drag::None)
        mMods = QGuiApplication::queryKeyboardModifiers();
    const bool here = view.camera == mCursorView;
    const bool shift = mMods & Qt::ShiftModifier, ctrl = mMods & Qt::ControlModifier;
    const bool del = here && deleting();
    // World positions once per frame: the face, edge and point passes below all read them.
    std::vector<glm::dvec3> worldAt;
    if (mRetopo)
    {
        worldAt.resize(mRetopo->pointCapacity());
        for (Index i = 0; i < mRetopo->pointCapacity(); ++i)
            if (mRetopo->pointValid(i))
                worldAt[i] = pointWorld(i);
        for (const auto& [i, at] : mMoved)
            if (i < worldAt.size())
                worldAt[i] = at;
    }
    auto world = [&](Index i) { return worldAt[i]; };

    if (showGuides())
        drawRetopoGuides(
            p, view, mGuides, [this](const glm::dvec3& w) { return symmetryImages(w); }, [&](const glm::dvec3& w) { return visible(w, view); });

    if (mRetopo)
    {
        const geo::Mesh& m = *mRetopo;
        s.tris3d.reserve(s.tris3d.size() + m.numFaces() * 6);
        std::vector<Index> pts;
        for (Index f = 0; f < m.faceCapacity(); ++f)
        {
            if (!m.faceValid(f))
                continue;
            pts.clear();
            m.forEachFaceCorner(f, [&](Index c) { pts.push_back(m.cornerPoint(c)); });
            glm::dvec3 a = world(pts[0]), n(0.0);
            for (size_t k = 1; k + 1 < pts.size(); ++k)
                n += glm::cross(world(pts[k]) - a, world(pts[k + 1]) - a);
            double len = glm::length(n);
            double facing = len > 0.0 ? std::abs(glm::dot(n / len, view.viewDir(a))) : 1.0;
            float g = float(0.04 + 0.2 * facing);
            glm::vec4 c(g, g, g, 0.45f);
            for (size_t k = 1; k + 1 < pts.size(); ++k)
                for (Index q : {pts[0], pts[k], pts[k + 1]})
                    s.tris3d.push_back({glm::dvec3(world(q)), c});
        }
        // A plain hover over a face shows it can be dragged.
        std::vector<Index> hotEdges = mMoveEdges;
        if (here && mDrag == Drag::None && !shift && !ctrl && !mTabDown && mHover.point == kInvalid && mHover.edge == kInvalid &&
            mHover.face != kInvalid && m.faceValid(mHover.face))
            m.forEachFaceCorner(mHover.face, [&](Index c) { hotEdges.push_back(m.cornerEdge(c)); });
        std::sort(hotEdges.begin(), hotEdges.end());
        for (Index e = 0; e < m.edgeCapacity(); ++e)
            if (m.edgeValid(e))
            {
                const bool hot = (here && e == mHover.edge && mDrag == Drag::None && !shift && !del) ||
                                 (!hotEdges.empty() && std::binary_search(hotEdges.begin(), hotEdges.end(), e));
                pushRetopoEdge(s, glm::vec3(world(m.edgePoint(e, 0))), glm::vec3(world(m.edgePoint(e, 1))),
                               hot ? kHotLinear : glm::vec4(0.6f, 0.6f, 0.6f, 1.0f), hot);
            }

        // Edge loop preview while Ctrl is held over an edge, or during the drag.
        Index loopEdge = mDrag == Drag::Loop ? mDragEdge : (here && mDrag == Drag::None && ctrl && !shift && !del && !mTabDown) ? mHover.edge : kInvalid;
        if (loopEdge != kInvalid && m.edgeValid(loopEdge))
        {
            if (mDrag == Drag::None)
                mLoopFraction = edgeFraction(loopEdge, mCursor, view);
            if (auto at = view.project(glm::mix(pointWorld(m.edgePoint(loopEdge, 0)), pointWorld(m.edgePoint(loopEdge, 1)), mLoopFraction)))
                p.label(*at + QPointF(12, -10), QString("%1%").arg(mLoopFraction * 100.0, 0, 'f', 0));
            std::vector<std::pair<glm::dvec3, glm::dvec3>> segs;
            loopPreview(loopEdge, mLoopFraction, segs);
            for (auto& [a, b] : segs)
            {
                s.linesOnTop.push_back({glm::dvec3(a), kHotLinear});
                s.linesOnTop.push_back({glm::dvec3(b), kHotLinear});
            }
        }
        if (mDrag == Drag::Extend && m.edgeValid(mDragEdge))
        {
            glm::dvec3 q[4] = {pointWorld(m.edgePoint(mDragEdge, 0)), pointWorld(m.edgePoint(mDragEdge, 1)), mExtendTo[1], mExtendTo[0]};
            for (int k : {0, 1, 2, 0, 2, 3})
                s.tris3d.push_back({glm::dvec3(q[k]), glm::vec4(0.6f, 0.6f, 0.6f, 0.5f)});
            for (int k = 0; k < 4; ++k)
            {
                s.linesOnTop.push_back({glm::dvec3(q[k]), kHotLinear});
                s.linesOnTop.push_back({glm::dvec3(q[(k + 1) % 4]), kHotLinear});
            }
        }

        // Tab Shift / Tab Ctrl: the edges that would extrude, then the strip while dragging.
        if (here && mDrag == Drag::None && mTabDown && shift != ctrl)
            drawRun(s, extrudeRun(mHover.edge, shift));
        if (mDrag == Drag::ExtendRun && mRunTo.size() == mRun.points.size())
        {
            drawRun(s, mRun);
            for (size_t i = 0; i < mRun.edges.size(); ++i)
            {
                size_t j = (i + 1) % mRun.points.size();
                glm::dvec3 q[4] = {pointWorld(mRun.points[i]), pointWorld(mRun.points[j]), mRunTo[j], mRunTo[i]};
                for (int k : {0, 1, 2, 0, 2, 3})
                    s.tris3d.push_back({glm::dvec3(q[k]), glm::vec4(0.6f, 0.6f, 0.6f, 0.5f)});
                for (int k = 1; k < 4; ++k)
                {
                    s.linesOnTop.push_back({glm::dvec3(q[k]), kHotLinear});
                    s.linesOnTop.push_back({glm::dvec3(q[(k + 1) % 4]), kHotLinear});
                }
            }
        }

        auto screen = projectPoints(view);
        const Index meeting = mPlaneSnap ? mDragPoint : mMergeTarget;
        if (mDrag == Drag::Tweak && meeting < screen.size() && screen[meeting])
        {
            std::vector<QPointF> ring;
            for (int k = 0; k < 32; ++k)
            {
                double a = k / 32.0 * 6.283185307179586;
                ring.push_back(*screen[meeting] + QPointF(std::cos(a), std::sin(a)) * 10.0);
            }
            p.polyline(ring, 2.0f, kHotColor, true);
        }
        // Points draw on the GPU, a light dot under a dark one; thousands of overlay discs were most of the frame. The
        // dark one is pulled further toward the camera (its unused selected size), so it lands on top.
        if (mProjected.dots)
        {
            auto linear = [](const glm::vec4& c) { return glm::vec4(srgbToLinear(c.r), srgbToLinear(c.g), srgbToLinear(c.b), c.a); };
            const float dpr = float(p.dpr());
            render::PointDraw rim, fill;
            rim.cloud = fill.cloud = mProjected.dots;
            rim.colors[render::PointDraw::Normal] = linear(kVertexRim);
            fill.colors[render::PointDraw::Normal] = linear(kVertexFill);
            rim.size = rim.selectedSize = 8.0f * dpr;
            fill.size = 5.0f * dpr;
            fill.selectedSize = 10.0f * dpr;
            s.points.push_back(std::move(rim));
            s.points.push_back(std::move(fill));
        }
        for (Index i : {mHover.point, mDrag == Drag::Tweak ? mDragPoint : kInvalid})
            if (i < screen.size() && screen[i] && ((here && i == mHover.point && !del) || (mDrag == Drag::Tweak && i == mDragPoint)))
            {
                p.disc(*screen[i], 6.0f, kHotColor, 16);
                p.disc(*screen[i], 3.5f, kHotColor, 12);
            }
    }

    for (size_t i = 0; i < mDots.size(); ++i)
    {
        glm::dvec3 dot = mDrag == Drag::DotMove && int(i) == mDragDot && mDotTo ? *mDotTo : mDots[i];
        for (const glm::dvec3& image : symmetryImages(dot))
            if (auto g = view.project(image); g && visible(image, view))
                p.disc(*g, 3.5f, kGhostDot, 12);
        if (!visible(dot, view))
            continue;
        if (auto sp = view.project(dot))
        {
            bool hot = (here && int(i) == mHover.dot && !del) || (mDrag == Drag::DotMove && int(i) == mDragDot);
            p.disc(*sp, hot ? 6.5f : 5.0f, kDotRim, 16);
            p.disc(*sp, hot ? 5.0f : 3.5f, kDotFill, 16);
        }
    }

    std::optional<Fill> fill;
    if (here && shift && !ctrl && (mDrag == Drag::None || mDrag == Drag::FillClick))
        fill = findFill(mCursor, view);
    if (fill)
    {
        const std::vector<glm::dvec3>& q = fill->points;
        for (size_t k = 1; k + 1 < q.size(); ++k)
            for (const glm::dvec3& v : {q[0], q[k], q[k + 1]})
                s.tris3d.push_back({glm::dvec3(v), kFillPreview});
        for (size_t k = 0; k < q.size(); ++k)
        {
            s.linesOnTop.push_back({glm::dvec3(q[k]), kHotLinear});
            s.linesOnTop.push_back({glm::dvec3(q[(k + 1) % q.size()]), kHotLinear});
        }
    }
    if (here && shift && !ctrl && !mTabDown && !fill && (mDrag == Drag::None || mDrag == Drag::FillClick))
        drawLineSnap(p, view);
    if (del)
        drawDeleteTarget(s, p, view);

    // The relax brush, while relaxing or when Shift has nothing to fill.
    if (here && shift && !ctrl && (mDrag == Drag::Relax || (!fill && (mDrag == Drag::None || mDrag == Drag::FillClick))))
    {
        std::vector<QPointF> circle;
        for (int k = 0; k < 48; ++k)
        {
            double a = k / 48.0 * 6.283185307179586;
            circle.push_back(mCursor + QPointF(std::cos(a), std::sin(a)) * mBrush);
        }
        p.polyline(circle, 1.5f, kTopoBrush, true);
    }
    if (mRefBvh.empty())
        drawToolStatus(p, view, {.tool = "Retopo Draw", .prompt = "select a reference mesh"});
    else if (here && mTabDown && ctrl && !shift)
        drawToolStatus(p, view,
                       {.tool = "Retopo Draw",
                        .mode = "extrude to angle",
                        .fields = {{"angle", QString("%1\u00b0").arg(int(std::lround(extrudeAngle())))}},
                        .keys = {{"wheel", "angle"}}});
    else if (here && mTabDown && shift && !ctrl)
        drawToolStatus(p, view, {.tool = "Retopo Draw", .mode = "extrude edge loop", .keys = {{"drag border", "extrude the loop"}}});
    else
        drawToolStatus(p, view, status(here ? mMods : Qt::NoModifier));
}

ToolStatus RetopoDrawTool::status(Qt::KeyboardModifiers mods) const
{
    const bool shift = mods & Qt::ShiftModifier, ctrl = mods & Qt::ControlModifier;
    ToolStatus st{.tool = "Retopo Draw", .subject = QString::fromStdString(mRetopoName).section('|', -1)};
    if (mSymmetry)
        st.symmetry = ToolSymmetry{true};
    // The keys follow the modifiers held, so each one shows what it adds.
    if (mTabDown)
    {
        st.mode = "extend";
        st.keys = {{"drag border", "extend a strip"}, {"+Shift", "whole loop"}, {"+Ctrl", "to the extrude angle"}};
    }
    else if (mDrag == Drag::Loop)
    {
        st.mode = "loop";
        st.keys = {{"+Shift", "snap"}};
    }
    else if (ctrl && shift && (mods & Qt::AltModifier))
    {
        st.mode = "delete loop";
        st.keys = {{"click edge", "delete its loop"}};
    }
    else if (ctrl && !shift && (mods & Qt::AltModifier))
    {
        st.mode = "delete";
        st.keys = {{"click", "delete face, vertex or dot"}};
    }
    else if (ctrl && shift)
    {
        st.mode = "delete";
        st.keys = {{"click", "delete edge, face, vertex or dot"}, {"double-click face", "delete its piece"}, {"+Alt click edge", "delete loop"}};
    }
    else if (shift)
    {
        st.mode = "fill";
        st.keys = {{"click", "fill, or a snapped dot"}, {"drag", "relax"}, {"wheel", "brush size"}};
    }
    else if (ctrl)
    {
        st.mode = "loop";
        st.keys = {{"drag edge", "insert loop"}, {"middle-drag edge", "move loop"}, {"+Shift click", "delete"}};
    }
    else
    {
        st.prompt = mDots.empty() ? "click to place dots" : "Shift-click to fill a face";
        st.keys = {{"Shift-click", "fill"},
                   {"Shift-drag", "relax"},
                   {"Ctrl-drag", "edge loop"},
                   {"Tab-drag", "extend border"},
                   {"drag", "move vertex, edge or face"},
                   {"Ctrl+middle-drag", "move loop"},
                   {"Ctrl+Shift+middle-click mesh", "set reference"},
                   {"Ctrl+Shift-click", "delete"},
                   {"Ctrl+Shift double-click face", "delete its piece"},
                   {"Ctrl+Shift+Alt-click edge", "delete loop"},
                   {"Backspace", "last dot"},
                   {"Esc", "exit"}};
    }
    return st;
}

void RetopoDrawTool::drawLineSnap(OverlayPainter& p, const ViewInfo& view) const
{
    auto snap = lineSnap(mCursor, view);
    if (!snap)
        return;
    const auto& [anchor, s] = *snap;
    // Sampled along the surface, so the dashes follow it over curves.
    std::vector<QPointF> run;
    const int samples = 32;
    for (int i = 0; i <= samples; ++i)
    {
        glm::dvec3 w = i == 0 ? anchor : i == samples ? s.point : onSurfaceAlong(glm::mix(anchor, s.point, i / double(samples)), s.axis);
        std::optional<QPointF> sp = visible(w, view) ? view.project(w) : std::nullopt;
        if (sp)
            run.push_back(*sp);
        if ((!sp || i == samples) && run.size() > 1)
            p.dashedPolyline(run, 1.5f, 6.0f, kHotColor);
        if (!sp)
            run.clear();
    }
    if (auto sp = view.project(s.point); sp && visible(s.point, view))
    {
        std::vector<QPointF> ring;
        for (int k = 0; k < 24; ++k)
        {
            double a = k / 24.0 * 6.283185307179586;
            ring.push_back(*sp + QPointF(std::cos(a), std::sin(a)) * 7.0);
        }
        p.polyline(ring, 1.5f, kHotColor, true);
        p.disc(*sp, 3.5f, kDotFill, 16);
        p.label(*sp + QPointF(10.0, -10.0), QString("%1\u00b0 %2").arg(s.degrees, 0, 'g', 4).arg(snapObjectSpace() ? "object" : "world"));
    }
}

void RetopoDrawTool::drawDeleteTarget(render::FrameState& s, OverlayPainter& p, const ViewInfo& view) const
{
    const std::vector<Index> edges = deleteEdgesAt(mCursor, view);
    for (Index e : edges)
    {
        const glm::dvec3 wa = pointWorld(mRetopo->edgePoint(e, 0)), wb = pointWorld(mRetopo->edgePoint(e, 1));
        const auto a = view.project(wa), b = view.project(wb);
        if (!a || !b || !visible(wa, view) || !visible(wb, view))
            continue;
        p.line(*a, *b, 6.0f, kHandleRim);
        p.line(*a, *b, 3.5f, kHotColor);
    }
    if (!edges.empty() || ((mMods & Qt::ShiftModifier) && (mMods & Qt::AltModifier)))
        return;
    if (mHover.dot >= 0 && mHover.dot < int(mDots.size()))
    {
        if (auto sp = view.project(mDots[mHover.dot]))
        {
            p.disc(*sp, 8.0f, kHotColor, 16);
            p.disc(*sp, 5.0f, kDotRim, 16);
        }
        return;
    }
    if (!mRetopo)
        return;
    const geo::Mesh& m = *mRetopo;
    // Deleting a vertex takes its faces with it, so those light up too.
    std::vector<Index> faces;
    if (mHover.point != kInvalid && m.pointValid(mHover.point))
    {
        for (Index f = 0; f < m.faceCapacity(); ++f)
            if (m.faceValid(f))
                if (std::vector<Index> pts = m.facePoints(f); std::find(pts.begin(), pts.end(), mHover.point) != pts.end())
                    faces.push_back(f);
    }
    else if (mHover.face != kInvalid && m.faceValid(mHover.face))
        faces.push_back(mHover.face);
    for (Index f : faces)
    {
        std::vector<Index> pts = m.facePoints(f);
        for (size_t k = 1; k + 1 < pts.size(); ++k)
            for (Index q : {pts[0], pts[k], pts[k + 1]})
                s.tris3d.push_back({glm::dvec3(pointWorld(q)), kDeleteFace});
        for (size_t k = 0; k < pts.size(); ++k)
        {
            s.linesOnTop.push_back({glm::dvec3(pointWorld(pts[k])), kHotLinear});
            s.linesOnTop.push_back({glm::dvec3(pointWorld(pts[(k + 1) % pts.size()])), kHotLinear});
        }
    }
    if (mHover.point != kInvalid && m.pointValid(mHover.point))
        if (auto sp = view.project(pointWorld(mHover.point)))
        {
            p.disc(*sp, 7.0f, kHotColor, 16);
            p.disc(*sp, 4.0f, kVertexFill, 12);
        }
}

bool fillCorner(const geo::Mesh& m, Index p) { return m.isBoundaryPoint(p) || m.pointFaces(p).empty(); }

bool fillOverlaps(const geo::Mesh& m, const std::vector<std::optional<QPointF>>& projected, const std::vector<Index>& points,
                  const std::vector<QPointF>& poly)
{
    const size_t n = points.size();
    for (size_t i = 0; i < n; ++i)
        for (size_t j = i + 1; j < n; ++j)
        {
            const Index a = points[i], b = points[j];
            if (a == kInvalid || b == kInvalid)
                continue;
            const bool side = j == i + 1 || (i == 0 && j == n - 1);
            const Index e = m.findEdge(a, b);
            if (side && e != kInvalid)
            {
                if (!m.isBoundaryEdge(e))
                    return true;
                continue;
            }
            // Two corners of one face, joined any way but along its border, put the fill over that face.
            for (Index f : m.pointFaces(a))
                if (std::vector<Index> pts = m.facePoints(f); std::find(pts.begin(), pts.end(), b) != pts.end())
                    return true;
        }

    auto isCorner = [&](Index p) { return std::find(points.begin(), points.end(), p) != points.end(); };
    for (Index p = 0; p < projected.size(); ++p)
        if (projected[p] && !isCorner(p) && insidePolygon(*projected[p], poly))
            return true;
    auto turn = [](QPointF a, QPointF b, QPointF c) { return (b.x() - a.x()) * (c.y() - a.y()) - (b.y() - a.y()) * (c.x() - a.x()); };
    for (Index e = 0; e < m.edgeCapacity(); ++e)
    {
        if (!m.edgeValid(e))
            continue;
        const Index p = m.edgePoint(e, 0), q = m.edgePoint(e, 1);
        if (!projected[p] || !projected[q])
            continue;
        for (size_t k = 0; k < n; ++k)
        {
            const size_t l = (k + 1) % n;
            if (points[k] == p || points[k] == q || points[l] == p || points[l] == q)
                continue;
            const QPointF a = poly[k], b = poly[l];
            if (turn(a, b, *projected[p]) * turn(a, b, *projected[q]) < 0.0 && turn(*projected[p], *projected[q], a) * turn(*projected[p], *projected[q], b) < 0.0)
                return true;
        }
    }
    return false;
}

std::vector<int> smallestFillAround(QPointF px, const std::vector<QPointF>& screen, const std::function<bool(const std::vector<int>&)>& accept)
{
    std::vector<int> near(screen.size());
    std::iota(near.begin(), near.end(), 0);
    std::stable_sort(near.begin(), near.end(), [&](int a, int b) { return distPx(screen[a], px) < distPx(screen[b], px); });
    if (near.size() > 8)
        near.resize(8);
    std::vector<int> best;
    double bestPerimeter = std::numeric_limits<double>::max();
    const int n = int(near.size());
    for (int size : {4, 3})
    {
        std::vector<int> pick(size);
        auto tryCombo = [&]() {
            std::vector<int> order;
            for (int i : pick)
                order.push_back(near[i]);
            QPointF c(0, 0);
            for (int i : order)
                c += screen[i] / double(size);
            // Counter-clockwise as seen on screen (y points down), so the face points at the camera.
            std::sort(order.begin(), order.end(), [&](int a, int b) {
                return std::atan2(-(screen[a].y() - c.y()), screen[a].x() - c.x()) < std::atan2(-(screen[b].y() - c.y()), screen[b].x() - c.x());
            });
            std::vector<QPointF> poly;
            for (int i : order)
                poly.push_back(screen[i]);
            if (!convex(poly) || !insidePolygon(px, poly))
                return;
            double per = 0.0;
            for (size_t k = 0; k < poly.size(); ++k)
                per += distPx(poly[k], poly[(k + 1) % poly.size()]);
            if (per < bestPerimeter && (!accept || accept(order)))
            {
                bestPerimeter = per;
                best = order;
            }
        };
        std::function<void(int, int)> rec = [&](int start, int depth) {
            if (depth == size)
            {
                tryCombo();
                return;
            }
            for (int i = start; i < n; ++i)
            {
                pick[depth] = i;
                rec(i + 1, depth + 1);
            }
        };
        rec(0, 0);
        if (!best.empty())
            break;
    }
    return best;
}

RetopoDrawTool* activeRetopoDraw() { return dynamic_cast<RetopoDrawTool*>(viewportTools::active()); }

namespace
{
/** The reference Set Retopo Reference picks: the first selected mesh that isn't the retopo mesh. */
scene::Node* selectedSurface(const std::string& retopo)
{
    scene::Graph& g = scene::Graph::current();
    for (scene::NodeId id : g.selection())
        if (scene::Node* n = g.node(id); n && n->type().isA("mesh") && n->path() != retopo)
            return n;
    return nullptr;
}

/** Connects the retopo mesh to the reference, creating it (with the reference's symmetry) when it doesn't exist yet. */
bool connectReference(const std::string& retopo, const scene::Node& ref)
{
    try
    {
        ops::execute("retopoDrawSetReference", {{"mesh", retopo}, {"reference", ref.path()}, {"create", true}}, CallSource::UI);
    }
    catch (const std::exception& e)
    {
        log::error("{}", e.what());
        return false;
    }
    log::info("Retopo reference: {}. Retopo mesh: {}", ref.path(), retopo);
    return true;
}

void setReferenceFromSelection()
{
    scene::Graph& g = scene::Graph::current();
    if (RetopoDrawTool* tool = activeRetopoDraw())
    {
        if (scene::Node* ref = selectedSurface(tool->retopoName()))
            tool->setReference(ref->id());
        else
            log::warn("Set Retopo Reference: no mesh selected");
        return;
    }
    if (TopologyTool* topo = activeTopologyTool())
    {
        scene::Node* ref = selectedSurface(topo->retopoName());
        if (!ref)
        {
            log::warn("Set Retopo Reference: no mesh selected");
            return;
        }
        std::string retopo = topo->retopoName();
        TopoMode mode = topo->mode();
        if (connectReference(retopo, *ref))
            viewportTools::set(std::make_unique<TopologyTool>(ref->id(), retopo, mode));
        return;
    }
    // A selected retopo mesh takes the other selected mesh as its reference.
    for (scene::NodeId id : g.selection())
        if (retopo::retopoDrawReference(g, id) != scene::kNoNode)
            if (scene::Node* ref = selectedSurface(g.node(id)->path()))
            {
                connectReference(g.node(id)->path(), *ref);
                return;
            }
    if (surfaceSnap::active())
        if (std::optional<retopo::RetopoDrawTargets> t = retopoSession(); t && findNode(t->retopo))
        {
            connectRetopoSession(*t);
            return;
        }
    // Otherwise the selected mesh becomes the reference, and its retopo mesh is made now.
    std::optional<retopo::RetopoDrawTargets> t = retopo::resolveRetopoDraw(g, g.selection());
    scene::Node* ref = t ? g.node(t->reference) : nullptr;
    if (!ref)
    {
        log::warn("Set Retopo Reference: no mesh selected");
        return;
    }
    connectReference(t->retopo, *ref);
}

bool isMeshNode(scene::NodeId id)
{
    scene::Node* n = scene::Graph::current().node(id);
    return n && n->type().isA("mesh");
}

/** Edits retopo on reference: connects the pair, then starts Retopo Draw, or restarts the topology tool that was running. */
bool startSession(scene::NodeId retopo, scene::NodeId reference, std::optional<TopoMode> mode)
{
    if (!isMeshNode(retopo) || !isMeshNode(reference) || retopo == reference)
        return false;
    const retopo::RetopoDrawTargets t{reference, scene::Graph::current().node(retopo)->path()};
    if (!connectRetopoSession(t))
        return false;
    if (mode)
        viewportTools::set(std::make_unique<TopologyTool>(t.reference, t.retopo, *mode));
    else
        viewportTools::set(std::make_unique<RetopoDrawTool>(t.reference, t.retopo));
    return true;
}

std::optional<TopoMode> runningMode()
{
    TopologyTool* topo = activeTopologyTool();
    return topo ? std::optional(topo->mode()) : std::nullopt;
}

/** Waits for a click on the reference or the retopo mesh, then starts the session on the pair. */
class RetopoPickTool final : public ViewportTool
{
public:
    /** known is the other mesh of the pair, kNoNode when there isn't one yet. */
    RetopoPickTool(RetopoPick what, scene::NodeId known, std::optional<TopoMode> mode) : mWhat(what), mKnown(known), mMode(mode) {}

    RetopoPick what() const { return mWhat; }
    scene::NodeId known() const { return mKnown; }
    const char* name() const override { return "Pick Retopo Mesh"; }
    std::optional<QCursor> cursor() const override { return QCursor(Qt::PointingHandCursor); }

    bool mousePress(QMouseEvent* e, const ViewInfo& view) override
    {
        if (e->button() != Qt::LeftButton)
            return false;
        const scene::NodeId picked = under(e->position(), view);
        if (picked == scene::kNoNode)
        {
            log::warn("Retopo: no mesh there");
            return true;
        }
        take(picked);
        return true;
    }

    bool picksNodes() const override { return true; }
    void cancelPick() override
    {
        QTimer::singleShot(0, [] { viewportTools::set(nullptr); });
    }
    // Esc is bound, and the hotkeys take it before the Outliner would.
    bool hotkey(const QKeyEvent& e, std::string_view) override
    {
        if (e.key() != Qt::Key_Escape)
            return false;
        cancelPick();
        return true;
    }
    void pickNode(scene::NodeId id) override
    {
        if (!isMeshNode(id))
            log::warn("Retopo: that isn't a mesh");
        else if (id == mKnown)
            log::warn("Retopo: that is already the {}", mWhat == RetopoPick::Retopo ? "reference" : "retopo mesh");
        else
            take(id);
    }

    void take(scene::NodeId picked)
    {
        const scene::NodeId retopo = mWhat == RetopoPick::Retopo ? picked : mKnown;
        scene::NodeId reference = mWhat == RetopoPick::Retopo ? mKnown : picked;
        if (reference == scene::kNoNode)
            reference = retopo::retopoDrawReference(scene::Graph::current(), retopo);
        // Not from inside this handler: set() destroys this tool.
        QTimer::singleShot(0, [retopo, reference, mode = mMode] {
            if (reference == scene::kNoNode)
                viewportTools::set(std::make_unique<RetopoPickTool>(RetopoPick::Reference, retopo, mode));
            else if (retopo == scene::kNoNode)
                viewportTools::set(std::make_unique<RetopoPickTool>(RetopoPick::Retopo, reference, mode));
            else
                startSession(retopo, reference, mode);
        });
    }

    bool mouseMove(QMouseEvent* e, const ViewInfo& view) override
    {
        scene::Node* n = scene::Graph::current().node(under(e->position(), view));
        mHover = n ? QString::fromStdString(n->path()) : QString();
        viewportTools::requestRedraw();
        return false;
    }

    bool keyPress(QKeyEvent* e, const ViewInfo&) override
    {
        if (e->key() != Qt::Key_Escape)
            return false;
        QTimer::singleShot(0, [] { viewportTools::set(nullptr); });
        return true;
    }

    void draw(render::FrameState&, OverlayPainter& p, const ViewInfo& view) override
    {
        const bool retopo = mWhat == RetopoPick::Retopo;
        drawToolStatus(p, view,
                       {.tool = "Retopo",
                        .subject = mHover,
                        .prompt = retopo ? "click the mesh to retopologize, here or in the Outliner" : "click the mesh to use as reference, here or in the Outliner",
                        .keys = {{"click", retopo ? "set retopo mesh" : "set reference"}, {"Esc", "cancel"}}});
    }

private:
    scene::NodeId under(QPointF px, const ViewInfo& view) const
    {
        glm::dvec3 o, d;
        view.ray(px, o, d);
        std::vector<scene::NodeId> exclude;
        if (mKnown != scene::kNoNode)
            exclude.push_back(mKnown);
        const auto hit = surfaceSnap::firstHit(o, d, exclude);
        return hit ? hit->node : scene::kNoNode;
    }

    RetopoPick mWhat;
    scene::NodeId mKnown;
    std::optional<TopoMode> mMode;
    QString mHover;
};

void beginPick(RetopoPick what)
{
    if (activeRetopoPick() == what)
    {
        viewportTools::set(nullptr);
        return;
    }
    scene::NodeId known = scene::kNoNode;
    if (std::optional<retopo::RetopoDrawTargets> t = retopoSession())
    {
        scene::Node* mesh = findNode(t->retopo);
        // A lone selected mesh with no retopo mesh yet is the one to edit once its reference is picked.
        if (what == RetopoPick::Reference)
            known = mesh ? mesh->id() : t->reference;
        else if (activeRetopoDraw() || activeTopologyTool())
            known = t->reference;
    }
    viewportTools::set(std::make_unique<RetopoPickTool>(what, known, runningMode()));
}

void retopoExistingMesh()
{
    viewportTools::set(nullptr);
    scene::Graph& g = scene::Graph::current();
    std::vector<scene::NodeId> meshes;
    for (scene::NodeId id : g.selection())
        if (isMeshNode(id) && !surfaceSnap::isSurface(id))
            meshes.push_back(id);
    const std::vector<scene::NodeId> live = surfaceSnap::surfaces();
    if (meshes.size() > 1)
        log::warn("Retopo Existing Mesh: select only the mesh to retopologize, then click its reference");
    else if (meshes.empty())
        viewportTools::set(std::make_unique<RetopoPickTool>(RetopoPick::Retopo, live.empty() ? scene::kNoNode : live.front(), std::nullopt));
    else if (!live.empty())
        startSession(meshes[0], live.front(), std::nullopt);
    else if (scene::NodeId ref = retopo::retopoDrawReference(g, meshes[0]); ref != scene::kNoNode)
        startSession(meshes[0], ref, std::nullopt);
    else
        viewportTools::set(std::make_unique<RetopoPickTool>(RetopoPick::Reference, meshes[0], std::nullopt));
}

void retopoNewMesh()
{
    viewportTools::set(nullptr);
    scene::Graph& g = scene::Graph::current();
    scene::Node* ref = selectedSurface({});
    if (!ref)
    {
        log::warn("New Retopo Mesh: select the mesh to draw on");
        return;
    }
    std::string name = ref->name() + "_retopo";
    for (int i = 1; !g.findAll(name).empty(); ++i)
        name = ref->name() + "_retopo" + std::to_string(i);
    if (connectReference(name, *ref))
        viewportTools::set(std::make_unique<RetopoDrawTool>(ref->id(), name));
}

void conformToReference(const char* name, json call)
{
    std::optional<retopo::RetopoDrawTargets> t = retopoSession();
    if (!t || !findNode(t->retopo))
    {
        log::warn("{}: no retopo mesh. Select it, or use Edit Selected", name);
        return;
    }
    UndoChunk chunk(name);
    if (!connectRetopoSession(*t))
        return;
    try
    {
        call["mesh"] = t->retopo;
        ops::execute("retopoConform", call, CallSource::UI);
    }
    catch (const CommandError& e)
    {
        log::error("{}", e.what());
    }
}

void stepSnapAngle(int dir)
{
    double current = RetopoDrawTool::snapAngle();
    double next = current;
    if (dir > 0)
    {
        for (double v : gizmo::kRotateSteps)
            if (v > current + 1e-9)
            {
                next = v;
                break;
            }
    }
    else
        for (double v : gizmo::kRotateSteps)
            if (v < current - 1e-9)
                next = v;
    RetopoDrawTool::setSnapAngle(next);
    log::info("Retopo Draw snap angle: {}\u00b0", next);
}
} // namespace

std::optional<retopo::RetopoDrawTargets> retopoSession()
{
    if (TopologyTool* topo = activeTopologyTool())
        return retopo::RetopoDrawTargets{topo->reference(), topo->retopoName()};
    if (RetopoDrawTool* draw = activeRetopoDraw())
        return retopo::RetopoDrawTargets{draw->reference(), draw->retopoName()};
    scene::Graph& g = scene::Graph::current();
    if (const std::vector<scene::NodeId> live = surfaceSnap::surfaces(); !live.empty())
        for (scene::NodeId id : g.selection())
            if (isMeshNode(id) && !surfaceSnap::isSurface(id))
                return retopo::RetopoDrawTargets{live.front(), g.node(id)->path()};
    return retopo::resolveRetopoDraw(g, g.selection());
}

bool connectRetopoSession(const retopo::RetopoDrawTargets& t)
{
    scene::Graph& g = scene::Graph::current();
    scene::Node* mesh = findNode(t.retopo);
    scene::Node* ref = g.node(t.reference);
    if (!mesh || !ref || retopo::retopoDrawReference(g, mesh->id()) == ref->id())
        return true;
    return connectReference(t.retopo, *ref);
}

bool setSessionReference(scene::NodeId reference)
{
    const std::optional<retopo::RetopoDrawTargets> t = retopoSession();
    if (!t)
        return false;
    scene::Node* mesh = findNode(t->retopo);
    return startSession(mesh ? mesh->id() : t->reference, reference, runningMode());
}

bool pickSessionReference(QPointF px, const ViewInfo& view)
{
    const std::optional<retopo::RetopoDrawTargets> t = retopoSession();
    if (!t)
        return false;
    scene::Node* mesh = findNode(t->retopo);
    glm::dvec3 o, d;
    view.ray(px, o, d);
    const auto hit = surfaceSnap::firstHit(o, d, {mesh ? mesh->id() : t->reference});
    if (!hit)
    {
        log::warn("Set Retopo Reference: no mesh there");
        return false;
    }
    QTimer::singleShot(0, [node = hit->node] { setSessionReference(node); });
    return true;
}

RetopoPick activeRetopoPick()
{
    auto* tool = dynamic_cast<RetopoPickTool*>(viewportTools::active());
    return tool ? tool->what() : RetopoPick::None;
}

scene::NodeId retopoPickPartner()
{
    auto* tool = dynamic_cast<RetopoPickTool*>(viewportTools::active());
    return tool ? tool->known() : scene::kNoNode;
}

void registerRetopoActions()
{
    actions::add({
        .id = "retopo.newMesh",
        .label = "New Retopo Mesh",
        .category = "Topology",
        .run = retopoNewMesh,
        .doc = "Starts a new retopo mesh on the selected mesh.",
        .python = "lila.ui.run_action(\"retopo.newMesh\")",
        .keywords = {"quad draw", "retopology"},
    });
    actions::add({
        .id = "retopo.editExisting",
        .label = "Retopo Existing Mesh",
        .category = "Topology",
        .run = retopoExistingMesh,
        .doc = "Edits the selected mesh with the topology tools. Click the mesh to use as its reference, unless it has one or a "
               "snap surface is set.",
        .python = "lila.ui.run_action(\"retopo.editExisting\")",
        .keywords = {"quad draw", "make live", "live surface", "convert", "modify"},
    });
    actions::add({
        .id = "retopo.pickReference",
        .label = "Pick Retopo Reference",
        .category = "Topology",
        .run = [] { beginPick(RetopoPick::Reference); },
        .doc = "Click a mesh in the viewport or the Outliner to make it the reference.",
        .python = "lila.ui.run_action(\"retopo.pickReference\")",
        .checked = [] { return activeRetopoPick() == RetopoPick::Reference; },
        .keywords = {"make live", "live surface"},
    });
    actions::add({
        .id = "retopo.pickMesh",
        .label = "Pick Retopo Mesh",
        .category = "Topology",
        .run = [] { beginPick(RetopoPick::Retopo); },
        .doc = "Click a mesh in the viewport or the Outliner to edit it as the retopo mesh.",
        .python = "lila.ui.run_action(\"retopo.pickMesh\")",
        .checked = [] { return activeRetopoPick() == RetopoPick::Retopo; },
    });
    actions::add({
        .id = "retopo.conform",
        .label = "Conform to Reference",
        .category = "Topology",
        .run = [] { conformToReference("Conform to Reference", json::object()); },
        .doc = "Moves every point of the retopo mesh, borders included, onto the closest point of its reference.",
        .python = "retopoConform(mesh=\"body_retopo\")",
        .keywords = {"project", "shrinkwrap", "snap", "reproject"},
    });
    actions::add({
        .id = "retopo.smartInterior",
        .label = "Smart Conform Interior",
        .category = "Topology",
        .run = [] { conformToReference("Smart Conform Interior", {{"area", "interior"}, {"fit", true}}); },
        .doc = "Moves the points inside the retopo mesh onto its reference and along it, so the faces lie closer to the reference. "
               "Border points stay.",
        .python = "retopoConform(mesh=\"body_retopo\", area=\"interior\", fit=True)",
        .keywords = {"project", "shrinkwrap", "snap", "fit", "ridge"},
    });
    actions::add({
        .id = "retopo.smartBorders",
        .label = "Smart Conform Borders",
        .category = "Topology",
        .run = [] { conformToReference("Smart Conform Borders", {{"area", "border"}, {"border", true}}); },
        .doc = "Moves the retopo mesh's border onto the reference, and onto the reference's borders, hard edges and corners where they "
               "are near. Points inside the mesh stay.",
        .python = "retopoConform(mesh=\"body_retopo\", area=\"border\", border=True)",
        .keywords = {"project", "shrinkwrap", "snap", "edge", "corner", "outline"},
    });
    actions::add({
        .id = "retopo.smartConform",
        .label = "Smart Conform",
        .category = "Topology",
        .run = [] { conformToReference("Smart Conform", {{"fit", true}, {"border", true}}); },
        .doc = "Conforms the retopo mesh to its reference, matches its border to the reference's borders, hard edges and corners, and "
               "slides the points inside it along the surface so its faces lie closer.",
        .python = "retopoConform(mesh=\"body_retopo\", fit=True, border=True)",
        .keywords = {"project", "shrinkwrap", "snap", "fit", "edge", "corner", "outline"},
    });
    registerRetopoPolesActions();
    actions::add({
        "retopo.draw",
        "Retopo Draw",
        "Mesh",
        [] {
            std::optional<retopo::RetopoDrawTargets> t = retopoSession();
            if (!t)
            {
                log::warn("Retopo Draw: select the reference mesh, or a retopo mesh to resume on");
                return;
            }
            if (connectRetopoSession(*t))
                viewportTools::set(std::make_unique<RetopoDrawTool>(t->reference, t->retopo));
        },
        nullptr,
        "Draw a new quad mesh over the selected reference, or resume on a selected retopo mesh. Click dots, Shift-click to fill "
        "(or place a dot on an angle-snapped line when there is nothing to fill). "
        "Ctrl-drag loops, Tab-drag extends (with Shift a whole loop, with Ctrl up to the extrude angle). Shift-drag relaxes, drag moves a vertex, edge or face. "
        "Ctrl+MMB-drag moves an edge loop, Ctrl+Shift-click deletes and Ctrl+Shift+Alt-click deletes an edge loop. Esc or Q/W/E/R exits.",
        "lila.ui.run_action(\"retopo.draw\")",
    });
    actions::add({
        .id = "retopo.setReference",
        .label = "Set Retopo Reference",
        .category = "Mesh",
        .run = setReferenceFromSelection,
        .doc = "Makes the selected mesh the reference the retopo tools draw on, and creates its retopo mesh (with the "
               "reference's symmetry) if there isn't one. With a retopo mesh and another mesh selected, that mesh becomes its new reference.",
        .python = "lila.ui.run_action(\"retopo.setReference\")",
    });
    actions::add({
        .id = "retopo.toggleSnapSpace",
        .label = "Retopo Snap in Object Space",
        .category = "Mesh",
        .run = [] { RetopoDrawTool::setSnapObjectSpace(!RetopoDrawTool::snapObjectSpace()); },
        .doc = "Retopo Draw's Shift line snap measures angles from the surface object's axes when on, from the world axes when off.",
        .python = "lila.prefs.set(\"general\", \"/retopoDraw/snapSpace\", \"world\")",
    });
    actions::add({
        .id = "retopo.increaseSnapAngle",
        .label = "Increase Retopo Snap Angle",
        .category = "Mesh",
        .run = [] { stepSnapAngle(1); },
        .doc = "Steps Retopo Draw's Shift line snap angle up to the next common angle.",
        .python = "lila.ui.run_action(\"retopo.increaseSnapAngle\")",
    });
    actions::add({
        .id = "retopo.decreaseSnapAngle",
        .label = "Decrease Retopo Snap Angle",
        .category = "Mesh",
        .run = [] { stepSnapAngle(-1); },
        .doc = "Steps Retopo Draw's Shift line snap angle down to the next common angle.",
        .python = "lila.ui.run_action(\"retopo.decreaseSnapAngle\")",
    });
    optionBox::addCustom("retopo.draw", [] {
        bool ok = false;
        double v = QInputDialog::getDouble(QApplication::activeWindow(), "Retopo Draw Options",
                                           "Extrude angle: Tab+Ctrl drag stops where the border turns more than this",
                                           RetopoDrawTool::extrudeAngle(), 1.0, 179.0, 0, &ok);
        if (ok)
            RetopoDrawTool::setExtrudeAngle(v);
    });
}
} // namespace lila::ui
