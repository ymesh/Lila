#include "ui/HudIssues.h"

#include "geo/Manifold.h"
#include "scene/HudStats.h"
#include "scene/MeshPaging.h"
#include "ui/ViewportWidgetDetail.h"

#include <QHelpEvent>
#include <QToolTip>

#include <atomic>
#include <set>
#include <thread>

namespace lila::ui::hud
{
namespace
{
constexpr geo::Index kWorkerEdges = 30000;

struct Search
{
    std::atomic<bool> done{false};
    std::shared_ptr<const retopo::MeshIssues> found;
};

struct SearchEntry
{
    std::weak_ptr<const geo::Mesh> mesh;
    std::vector<retopo::MeshIssue> issues;
    std::shared_ptr<Search> search;
};

std::shared_ptr<Search> startSearch(const scene::MeshPtr& mesh, const std::vector<retopo::MeshIssue>& issues)
{
    auto s = std::make_shared<Search>();
    auto work = [s, mesh, issues] {
        retopo::RepairOptions options;
        options.checks.fill(false);
        for (retopo::MeshIssue i : issues)
            options.set(i, true);
        s->found = std::make_shared<const retopo::MeshIssues>(retopo::findIssues(*mesh, options));
        s->done.store(true, std::memory_order_release);
    };
    if (mesh->numEdges() < kWorkerEdges)
        work();
    else
        std::thread(std::move(work)).detach();
    return s;
}
} // namespace

std::vector<scene::Node*> checkedMeshes(scene::Graph& g)
{
    std::vector<scene::Node*> out;
    for (scene::NodeId id : g.selection())
        // A lattice's inner walls share edges by design. Counting must never read a paged-out mesh back in.
        if (scene::Node* n = g.node(id);
            n && n->type().isA("mesh") && !n->type().isA("lattice") && !scene::paging::pagedOut(*n, scene::MeshNode::kOutMesh))
            out.push_back(n);
    return out;
}

std::vector<IssueHits> findIssueHits(scene::Graph& g, const std::vector<retopo::MeshIssue>& issues, bool& pending)
{
    static std::map<scene::NodeId, SearchEntry> entries;
    std::map<scene::NodeId, SearchEntry> kept;
    std::vector<IssueHits> out;
    for (scene::Node* n : checkedMeshes(g))
    {
        const scene::MeshPtr mesh = scene::modifiers::cage(g, n->id());
        if (!mesh)
            continue;
        SearchEntry& e = kept[n->id()];
        if (auto it = entries.find(n->id()); it != entries.end())
            e = std::move(it->second);
        if (!e.search || e.mesh.lock() != mesh || e.issues != issues)
            e = {mesh, issues, startSearch(mesh, issues)};
        if (!e.search->done.load(std::memory_order_acquire))
            pending = true;
        else if (e.search->found->total() > 0)
            out.push_back({n->id(), mesh, e.search->found});
    }
    entries = std::move(kept);
    return out;
}

void selectIssueHits(scene::Graph& g, const std::vector<retopo::MeshIssue>& issues)
{
    using retopo::MeshIssue;
    std::vector<MeshIssue> wanted = issues;
    nlohmann::json paths = nlohmann::json::array();
    bool edges = false;
    for (scene::Node* n : checkedMeshes(g))
    {
        paths.push_back(n->path());
        if (std::ranges::count(issues, MeshIssue::NonManifoldEdge))
            if (const scene::MeshPtr mesh = scene::modifiers::cage(g, n->id()))
                edges = edges || !geo::findNonManifold(*mesh).edges.empty();
    }
    // The points along bad edges can outnumber them, which would open vertex mode instead of showing the edges.
    if (edges)
        std::erase(wanted, MeshIssue::NonManifoldPoint);
    nlohmann::json args = {{"args", paths}, {"mode", "select"}};
    for (size_t i = 0; i < retopo::kIssueCount; ++i)
        args[retopo::issueName(MeshIssue(i))] = std::ranges::count(wanted, MeshIssue(i)) > 0;
    ops::execute("meshRepair", args, CallSource::UI);
}
} // namespace lila::ui::hud

namespace lila::ui
{
using namespace viewportDetail;

const hud::IssueRow* ViewportWidget::issueRowAt(QPointF at) const
{
    if (!hud::shown(mHudPanel, "meshIssues"))
        return nullptr;
    const auto it = std::ranges::find_if(mIssueRows, [&](const hud::IssueRow& r) { return r.rect.contains(at); });
    return it == mIssueRows.end() ? nullptr : &*it;
}

const hud::IssueRow* ViewportWidget::hoveredIssueRow() const
{
    return mIssueCursor ? issueRowAt(*mIssueCursor) : nullptr;
}

bool ViewportWidget::hoverIssues(std::optional<QPointF> at)
{
    const hud::IssueRow* before = hoveredIssueRow();
    mIssueCursor = at;
    const hud::IssueRow* now = hoveredIssueRow();
    if (now != before)
    {
        updateCursor();
        requestFrame();
    }
    if (now)
        clearPreselect();
    return now != nullptr;
}

bool ViewportWidget::issueRowClick(QPointF at)
{
    const hud::IssueRow* row = issueRowAt(at);
    if (!row)
        return false;
    // Copied: selecting redraws, which rebuilds the rows.
    const std::vector<retopo::MeshIssue> issues = row->issues;
    try
    {
        hud::selectIssueHits(scene::Graph::current(), issues);
    }
    catch (const std::exception& e)
    {
        log::error("{}", e.what());
    }
    requestFrame();
    return true;
}

bool ViewportWidget::issueToolTip(const QHelpEvent* e)
{
    const hud::IssueRow* row = issueRowAt(e->pos());
    if (!row)
        return false;
    QToolTip::showText(e->globalPos(), "Click to select them, then press F to frame them", this, row->rect.toAlignedRect());
    return true;
}

void ViewportWidget::drawIssueHover(render::FrameState& s, OverlayPainter& p)
{
    const hud::IssueRow* row = hoveredIssueRow();
    if (!row)
        return;
    scene::Graph& g = scene::Graph::current();
    bool pending = false;
    const std::vector<hud::IssueHits> hits = hud::findIssueHits(g, row->issues, pending);
    if (pending)
        QTimer::singleShot(50, this, [this] { requestFrame(); });

    const ViewInfo view = viewInfo();
    const glm::vec4 color = themeLinear("issueError", {0.79f, 0.12f, 0.07f, 1.0f});
    const glm::vec4 fill(glm::vec3(color), 0.45f);
    const QColor themed = themeColor("issueError");
    const glm::vec4 ink(themed.redF(), themed.greenF(), themed.blueF(), 1.0f);
    // Thick overlay lines are projected one by one, so a mesh full of faults gets the cheap thin ones alone.
    constexpr geo::Index kThickLimit = 20000;
    geo::Index total = 0;
    for (const hud::IssueHits& h : hits)
        total += h.found->total();

    // Components too small to see get a ring, one per patch of screen however many share it.
    constexpr double kSmallPx = 14.0, kRing = 11.0, kCell = 16.0;
    std::set<std::pair<int, int>> ringed;
    auto ring = [&](QPointF at) {
        if (rect().contains(at.toPoint()) && ringed.emplace(int(at.x() / kCell), int(at.y() / kCell)).second)
        {
            p.arc(at, kRing, 0.0, 360.0, 4.0f, {0.0f, 0.0f, 0.0f, 0.6f});
            p.arc(at, kRing, 0.0, 360.0, 2.0f, ink);
        }
    };

    for (const hud::IssueHits& h : hits)
    {
        const scene::Node* n = g.node(h.node);
        if (!n || !scene::hud::visibleInHierarchy(g, h.node) || !mIsolation.shows(h.node) || mLodHidden.contains(h.node))
            continue;
        const geo::Mesh& m = *h.mesh;
        const auto vis = isolate::visibility(&mIsolation, h.node, h.mesh);
        ComponentShape shape(*n, m, h.mesh, shownWorld(*n));
        shape.offsetFor(*n, view);

        QRectF box;
        bool any = false;
        auto grow = [&](QPointF at) {
            box = any ? QRectF(QPointF(std::min(box.left(), at.x()), std::min(box.top(), at.y())),
                               QPointF(std::max(box.right(), at.x()), std::max(box.bottom(), at.y())))
                      : QRectF(at, at);
            any = true;
        };
        // No depth test: a fault inside or behind the mesh still shows.
        auto segment = [&](const glm::dvec3& a, const glm::dvec3& b) {
            s.linesXray.push_back({a, color});
            s.linesXray.push_back({b, color});
            const std::optional<QPointF> pa = view.project(a), pb = view.project(b);
            if (pa)
                grow(*pa);
            if (pb)
                grow(*pb);
            if (pa && pb && total <= kThickLimit)
                p.line(*pa, *pb, 2.0f, ink);
        };
        auto ringIfSmall = [&] {
            if (any && std::max(box.width(), box.height()) < kSmallPx)
                ring(box.center());
            any = false;
        };
        for (uint32_t f : h.found->elements(retopo::IssueElement::Face))
            if (vis->face(f))
            {
                shape.forEachFillVertex(f, [&](const glm::dvec3& at) { s.tris3d.push_back({at, fill}); });
                shape.forEachOutline(f, segment);
                ringIfSmall();
            }
        for (uint32_t e : h.found->elements(retopo::IssueElement::Edge))
            if (vis->edge(e))
            {
                shape.forEachSegment(e, segment);
                ringIfSmall();
            }
        for (uint32_t pt : h.found->elements(retopo::IssueElement::Point))
            if (vis->point(pt))
                if (const std::optional<QPointF> at = view.project(shape.point(pt)))
                    ring(*at);
    }
}
} // namespace lila::ui
