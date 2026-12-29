#include "curve/EnvironmentNodes.h"
#include "curve/NodeHelpers.h"
#include "curve/Stitch.h"
#include "curve/Tessellate.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "geo/Bvh.h"
#include "math/MathCore.h"
#include "ops/CommandOptions.h"
#include "scene/MeshNodes.h"

#include <memory>

namespace lila::curve
{
using namespace scene;
using namespace helpers;
using json = nlohmann::json;
using D3 = glm::dvec3;
using T = ArgType;

namespace
{
const std::vector<std::string> kPatterns{"running", "zigzag", "cross", "blanket"};
const std::vector<std::string> kAligns{"center", "left", "right"};

StitchOptions optionsOf(const Node& n)
{
    StitchOptions o;
    o.pattern = StitchPattern(std::clamp<int64_t>(i(n, "pattern"), 0, 3));
    o.length = f(n, "stitchLength");
    o.gap = f(n, "stitchGap");
    o.rotation = f(n, "rotation");
    o.width = f(n, "stitchWidth");
    o.rows = int(i(n, "rows"));
    o.rowSpacing = f(n, "rowSpacing");
    o.align = StitchAlign(std::clamp<int64_t>(i(n, "rowAlign"), 0, 2));
    o.offset = f(n, "offset");
    o.diameter = f(n, "diameter");
    o.flatten = f(n, "flatten");
    o.plies = int(i(n, "plies"));
    o.twist = f(n, "twist");
    o.restHeight = f(n, "restHeight");
    o.inset = f(n, "insetDepth");
    o.sides = int(i(n, "sides"));
    o.segments = int(i(n, "segments"));
    o.jitter = f(n, "jitter");
    o.seed = uint32_t(i(n, "seed"));
    o.continuousUv = b(n, "continuousUv");
    o.uvScale = f(n, "uvScale");
    o.uvRandom = f(n, "uvRandom");
    o.range = pathRangeOf(n);
    return o;
}

/** Attr values for a preset's options, by attr name. */
json presetValues(const StitchOptions& o)
{
    return {{"pattern", stitchPatternName(o.pattern)},
            {"stitchLength", o.length},
            {"stitchGap", o.gap},
            {"rotation", o.rotation},
            {"stitchWidth", o.width},
            {"rows", o.rows},
            {"rowSpacing", o.rowSpacing},
            {"rowAlign", kAligns[size_t(o.align)]},
            {"diameter", o.diameter},
            {"flatten", o.flatten},
            {"plies", o.plies},
            {"twist", o.twist},
            {"restHeight", o.restHeight},
            {"insetDepth", o.inset},
            {"jitter", o.jitter}};
}

struct Surface
{
    MeshPtr mesh;
    std::shared_ptr<geo::MeshBvh> bvh;
    glm::dmat4 world, toLocal;
    glm::dmat3 normalToWorld;
};

/** The closest point over every connected surface mesh, world space; empty when none is connected. */
ClosestSurface closestOverSurfaces(const Node& n)
{
    auto surfaces = std::make_shared<std::vector<Surface>>();
    const auto& matrices = n.elements(idx(n, "surfaceMatrices"));
    for (const auto& [k, v] : n.elements(idx(n, "surfaces")))
    {
        const MeshPtr& mesh = std::get<MeshPtr>(v);
        if (!mesh || mesh->numFaces() == 0)
            continue;
        auto mx = std::ranges::find(matrices, k, [](const auto& e) { return e.first; });
        const glm::dmat4 world = mx != matrices.end() ? std::get<glm::dmat4>(mx->second) : glm::dmat4(1.0);
        surfaces->push_back({mesh, std::make_shared<geo::MeshBvh>(*mesh), world, glm::inverse(world), glm::transpose(glm::inverse(glm::dmat3(world)))});
    }
    if (surfaces->empty())
        return {};
    return [surfaces](const D3& p) -> std::optional<SurfacePoint> {
        std::optional<SurfacePoint> best;
        double bestDist = 1e300;
        for (const Surface& s : *surfaces)
        {
            geo::BvhClosest hit;
            if (!s.bvh->closestPoint(D3(s.toLocal * glm::dvec4(p, 1.0)), hit) || !s.mesh->faceValid(hit.face))
                continue;
            const D3 w(s.world * glm::dvec4(hit.point, 1.0));
            const double dist = glm::distance(w, p);
            if (dist >= bestDist)
                continue;
            const D3 nrm = s.normalToWorld * s.mesh->faceNormal(hit.face);
            bestDist = dist;
            best = SurfacePoint{w, glm::length(nrm) > 1e-12 ? glm::normalize(nrm) : D3(0, 1, 0)};
        }
        return best;
    };
}

/** Stitches along the input curves, on the surface meshes when any are connected. */
class StitchNode final : public Node
{
public:
    void compute(const EvalContext&) override
    {
        LILA_ZONE();

        const int out = idx(*this, "outMesh");
        try
        {
            const StitchOptions o = optionsOf(*this);
            const ClosestSurface snap = closestOverSurfaces(*this);

            geo::Mesh all;
            int count = 0;
            for (const Spline& s : in(*this, "inCurve"))
            {
                const Polyline pl = tessellate(s);
                if (pl.size() < 2)
                    continue;
                std::vector<D3> normals;
                if (snap)
                    for (const D3& p : pl.points)
                    {
                        const std::optional<SurfacePoint> hit = snap(p);
                        normals.push_back(hit ? hit->normal : D3(0, 1, 0));
                    }
                else
                {
                    FrameOptions fo;
                    fo.up = v(*this, "up");
                    fo.startNormal = fo.up;
                    for (const Frame& fr : frames(pl, fo))
                        normals.push_back(fr.n);
                }
                StitchResult r = buildStitches(pl.length, pl.closed, polylineSurface(pl.points, std::move(normals), pl.closed, snap), o);
                count += r.stitches;
                all.append(r.mesh);
            }
            setOutput(idx(*this, "stitchCount"), int64_t(count));
            setOutput(out, meshValue(std::move(all)));
        }
        catch (const std::exception& e)
        {
            log::warn("{}: {}", name(), e.what());
            setOutput(out, MeshPtr());
        }
    }
};

void registerStitchOptionLayout()
{
    namespace opt = ops::options;
    opt::Override o;
    o.order = {"preset",   "surfaces",   "pattern",  "stitchLength", "stitchGap", "rotation",   "stitchWidth", "rows",
               "rowSpacing", "rowAlign", "offset",   "diameter",     "flatten",   "plies",      "twist",       "restHeight",
               "insetDepth", "jitter",   "seed",     "continuousUv", "uvScale",   "uvRandom",   "sides",       "segments",
               "pathStart",  "pathEnd"};
    o.hidden = {"name"};
    o.sections = {{"rows", "Rows"},           {"rowSpacing", "Rows"},     {"rowAlign", "Rows"},    {"offset", "Rows"},
                  {"diameter", "Thread"},     {"flatten", "Thread"},      {"plies", "Thread"},     {"twist", "Thread"},
                  {"restHeight", "Thread"},   {"insetDepth", "Thread"},   {"jitter", "Hand Sewn"}, {"seed", "Hand Sewn"},
                  {"continuousUv", "UVs"},    {"uvScale", "UVs"},         {"uvRandom", "UVs"},     {"sides", "Quality"},
                  {"segments", "Quality"},    {"up", "Quality"},          {"pathStart", "Growth"},    {"pathEnd", "Growth"}};
    for (const char* cm : {"stitchLength", "stitchGap", "stitchWidth", "rowSpacing", "offset", "diameter", "restHeight", "insetDepth"})
        o.ranges[cm] = {0.0, 10.0, 0.01, " cm"};
    o.ranges["offset"] = {-10.0, 10.0, 0.01, " cm"};
    o.ranges["restHeight"] = {-1.0, 1.0, 0.005, " cm"};
    o.ranges["rotation"] = {-90.0, 90.0, 1.0, "\xC2\xB0"};
    o.labels = {{"stitchLength", "Length"}, {"stitchGap", "Gap"}, {"stitchWidth", "Width"}, {"rowAlign", "Centering"},
                {"insetDepth", "Inset Depth"}, {"continuousUv", "Continuous UV"}, {"uvRandom", "Random UV Offset"}};
    opt::setOverride("stitch", std::move(o));
}
} // namespace

void registerStitchType()
{
    if (types::find("curveStitch"))
        return;
    NodeType t;
    t.name = "curveStitch";
    t.icon = "line-dashed";
    t.doc = "Sewn thread along curves: running, zigzag, cross or blanket stitches arching in and out of the surface, in twisted "
            "plies, sitting on the closest of the connected meshes.";
    t.ownAttrs.push_back(dataIn("inCurve", "The stitch lines, world space.", false));
    // Paired by element: surfaceMatrices[k] places surfaces[k].
    t.ownAttrs.push_back({.name = "surfaces", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrHidden | AttrArray,
                          .doc = "The meshes the stitches are on. Each point takes the closest."});
    t.ownAttrs.push_back({.name = "surfaceMatrices", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0),
                          .flags = AttrInput | AttrHidden | AttrArray, .doc = "Each mesh's world matrix, by the same element."});
    const StitchOptions d;
    for (AttrDef a : {eAttr("pattern", kPatterns, 0, "How the thread runs: dashes, side-to-side diagonals, an X per stitch, or legs across joined along the line."),
                      fAttr("stitchLength", d.length, "Each stitch's length along the line, cm.", 0.01),
                      fAttr("stitchGap", d.gap, "Between stitches, cm.", 0.0),
                      fAttr("rotation", d.rotation, "Running: each stitch turned in the surface, degrees (a saddle stitch's slant).", -90.0, 90.0),
                      fAttr("stitchWidth", d.width, "Zigzag, cross and blanket: how far across the line a stitch reaches, cm.", 0.0),
                      iAttr("rows", d.rows, "Parallel rows of stitches.", 1, 16.0),
                      fAttr("rowSpacing", d.rowSpacing, "Between rows, cm.", 0.0),
                      eAttr("rowAlign", kAligns, 0, "Where extra rows go: centred on the line or to one side."),
                      fAttr("offset", d.offset, "The stitching moved across the line, cm."),
                      fAttr("diameter", d.diameter, "Thread thickness, cm.", 0.001),
                      fAttr("flatten", d.flatten, "0 round, toward 1 a flat ribbon pressed into the surface.", 0.0, 0.95),
                      iAttr("plies", d.plies, "Strands twisted into the thread.", 1, 3.0),
                      fAttr("twist", d.twist, "Turns of the plies per cm of thread.", 0.0),
                      fAttr("restHeight", d.restHeight, "How far the thread's underside is off the surface, cm. Negative sinks it in."),
                      fAttr("insetDepth", d.inset, "How deep the thread dives into its holes, cm.", 0.0),
                      fAttr("jitter", d.jitter, "Hand-sewn wobble in spacing, angle and length; 0 is machine-even.", 0.0, 1.0),
                      iAttr("seed", d.seed, "The wobble's seed."),
                      bAttr("continuousUv", d.continuousUv, "V runs on along the line from stitch to stitch. When off, each stitch starts at 0."),
                      fAttr("uvScale", d.uvScale, "Texture repeats per thread circumference along V.", 0.001),
                      fAttr("uvRandom", d.uvRandom, "Each stitch's V shifted by up to this much at random.", 0.0),
                      iAttr("sides", d.sides, "Sides round each ply.", 3, 32.0),
                      iAttr("segments", d.segments, "Rings along each stitch.", 2, 64.0),
                      vAttr("up", D3(0, 1, 0), "With no surface mesh: which way is out of the surface along the curve.")})
        t.ownAttrs.push_back(std::move(a));
    for (AttrDef& a : pathRangeAttrs("the line", "Stitches appear whole, one at a time."))
        t.ownAttrs.push_back(std::move(a));
    t.ownAttrs.push_back(meshOut());
    t.ownAttrs.push_back({.name = "stitchCount", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = scene::AttrOutput, .doc = "Stitches built."});
    t.create = [] { return std::make_unique<StitchNode>(); };
    types::registerType(std::move(t));
}

void registerStitchCommands()
{
    std::vector<FlagDef> flags = attrFlags("curveStitch");
    for (FlagDef fd : std::vector<FlagDef>{
             {"preset", "", T::String, nullptr, "Starting settings (flags given as well win).", stitchPresetNames()},
             nodeFlag({"surfaces", "srf", T::List, nullptr, "The meshes the stitches are on, each point on the closest (default: the selected meshes). [] for none."}, "mesh"),
             {"constructionHistory", "ch", T::Bool, true, "Keep the stitch node so editing the curve or settings updates the stitches."},
             {"name", "n", T::String, nullptr, "Mesh name; made unique."}})
        flags.push_back(std::move(fd));

    ops::registerCommand({
        .name = "stitch",
        .doc = "Sew thread along curves in rows. The stitches are running (saddle with rotation), zigzag, cross or blanket. The thread "
               "is geometry that arches in and out of the surface, with twisted plies and UVs along it. It goes on the closest "
               "of the meshes given. Editing the curve, the mesh or the settings updates the stitches. Returns [mesh, curveStitch] "
               "per curve.",
        .positionalDoc = "curves (default: the selected curves)",
        .flags = flags,
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            std::vector<Node*> curves;
            for (const json& p : a.positional)
            {
                Node* n = g.find(p.get<std::string>());
                if (!n || !n->type().isA("curve"))
                    throw CommandError("stitch: " + p.get<std::string>() + " is not a curve");
                curves.push_back(n);
            }
            std::vector<Node*> surfaces;
            if (a.has("surfaces"))
                for (const json& s : a.flags["surfaces"].is_array() ? a.flags["surfaces"] : json::array({a.flags["surfaces"]}))
                    surfaces.push_back(&meshNamed(g, s.get<std::string>(), "stitch"));
            for (NodeId id : g.selection())
                if (Node* n = g.node(id))
                {
                    if (a.positional.empty() && n->type().isA("curve"))
                        curves.push_back(n);
                    else if (!a.has("surfaces") && n->type().isA("mesh"))
                        surfaces.push_back(n);
                }
            if (curves.empty())
                throw CommandError("stitch: select the curves to stitch along");

            json values = json::object();
            if (a.has("preset"))
            {
                const std::optional<StitchOptions> p = stitchPreset(a.get<std::string>("preset"));
                if (!p)
                    throw CommandError("stitch: unknown preset " + a.get<std::string>("preset"));
                values = presetValues(*p);
            }
            for (auto& [k, val] : a.flags.items())
                if (!val.is_null())
                    values[k] = val;
            Args merged = a;
            merged.flags = values;

            json out = json::array();
            std::vector<NodeId> made;
            for (Node* curve : curves)
            {
                Node* op = g.createNode(*types::find("curveStitch"), {}, kNoNode, true);
                applyFlags(g, *op, merged, "stitch");
                g.connect({curve->id(), CurveShape::kWorldSpace, -1}, {op->id(), idx(*op, "inCurve"), -1});
                for (size_t k = 0; k < surfaces.size(); ++k)
                {
                    g.connect({surfaces[k]->id(), MeshNode::kOutMesh, -1}, {op->id(), idx(*op, "surfaces"), -1, int(k)});
                    g.connect({surfaces[k]->id(), Transform::kWorldMatrix, -1}, {op->id(), idx(*op, "surfaceMatrices"), -1, int(k)});
                }
                if (surfaces.empty() && math::upAxis() == math::UpAxis::Z)
                    g.setValue({op->id(), idx(*op, "up"), -1}, D3(0, 0, 1));
                Node* mesh = g.createNode(*types::find("mesh"), a.get<std::string>("name", "Stitches"), kNoNode, true);
                g.connect({op->id(), idx(*op, "outMesh"), -1}, {mesh->id(), MeshNode::kInMesh, -1});
                g.evaluate();
                if (op->as<int64_t>(idx(*op, "stitchCount")) == 0)
                    log::warn("stitch: no stitches along {} (shorter than one stitch?)", curve->path());
                json opName = op->path();
                if (!a.get<bool>("constructionHistory", true))
                {
                    bake(g, *op, {mesh->id(), MeshNode::kInMesh, -1});
                    opName = nullptr;
                }
                out.push_back(json::array({mesh->path(), opName}));
                made.push_back(mesh->id());
            }
            g.select(made);
            return out;
        },
        .examples = {"stitch('SeamCurve', surfaces=['Shoe', 'Tongue'], preset='heavyLeather')", "stitch('Hem', pattern='zigzag', stitchWidth=0.6, rows=2)"},
    });
    registerStitchOptionLayout();
}
} // namespace lila::curve
