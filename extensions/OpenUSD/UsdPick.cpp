#include "UsdPick.h"

#include <lila/Command.h>
#include <lila/Tasks.h>

#include <pxr/usd/pcp/layerStack.h>
#include <pxr/usd/pcp/node.h>
#include <pxr/usd/pcp/primIndex.h>
#include <pxr/usd/sdf/changeBlock.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/relationship.h>
#include <pxr/usd/usd/variantSets.h>
#include <pxr/usd/usdGeom/imageable.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/subset.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdSkel/animation.h>
#include <pxr/usd/usdSkel/blendShape.h>

#include <format>
#include <set>

PXR_NAMESPACE_USING_DIRECTIVE

namespace lila::usd
{
using nlohmann::json;

namespace
{
const Usd_PrimFlagsPredicate kListed = UsdPrimIsActive && UsdPrimIsDefined && !UsdPrimIsAbstract;

/** Collects the prims that chosen ones need, following relationships, shader connections and references within the file. */
struct Closure
{
    UsdStageRefPtr stage;
    /** Kept with everything below them. */
    std::set<SdfPath> whole;
    /** Kept themselves; what is below them is decided prim by prim. */
    std::set<SdfPath> single;
    std::vector<SdfPath> todo;

    bool kept(const SdfPath& p) const
    {
        for (const SdfPath& q : p.GetPrefixes())
            if (whole.count(q))
                return true;
        return false;
    }

    void add(const SdfPath& p)
    {
        if (kept(p))
            return;
        for (const SdfPath& q : p.GetPrefixes())
            if (q != p)
                if (const UsdPrim above = stage->GetPrimAtPath(q); above && !splits(above))
                    return add(q);
        whole.insert(p);
        todo.push_back(p);
    }

    void needs(const UsdPrim& prim, const SdfPathVector& targets)
    {
        for (const SdfPath& t : targets)
        {
            const SdfPath p = t.GetPrimPath();
            // A collection names its prim's property; the prim holding it is no dependency.
            if (!prim.GetPath().HasPrefix(p) && stage->GetPrimAtPath(p))
                add(p);
        }
    }

    void follow(const UsdPrim& prim, bool below)
    {
        for (const UsdRelationship& rel : prim.GetAuthoredRelationships())
        {
            const std::string name = rel.GetName().GetString();
            if (name == "proxyPrim" || name.starts_with("collection:"))
                continue;
            SdfPathVector targets;
            rel.GetForwardedTargets(&targets);
            std::erase_if(targets, [](const SdfPath& t) { return !t.IsPrimPath(); });
            needs(prim, targets);
        }
        if (isShading(prim))
            for (const UsdAttribute& a : prim.GetAuthoredAttributes())
            {
                SdfPathVector sources;
                if (a.GetConnections(&sources))
                    needs(prim, sources);
            }
        // A prim referenced from the same file passes its own active opinion on, so it can't be deactivated.
        const PcpPrimIndex& index = prim.GetPrimIndex();
        if (!index.IsValid())
            return;
        const PcpNodeRef root = index.GetRootNode();
        for (const PcpNodeRef& n : index.GetNodeRange())
        {
            if (n == root || n.GetLayerStack() != root.GetLayerStack())
                continue;
            const SdfPath p = n.GetPath().StripAllVariantSelections();
            if (p == prim.GetPath() || !stage->GetPrimAtPath(p))
                continue;
            if (below)
                add(p);
            else
                single.insert(p);
        }
    }

    void run()
    {
        while (!todo.empty())
        {
            const SdfPath p = todo.back();
            todo.pop_back();
            for (const SdfPath& q : p.GetPrefixes())
                if (q != p)
                    if (const UsdPrim above = stage->GetPrimAtPath(q))
                        follow(above, false);
            for (const UsdPrim& prim : UsdPrimRange(stage->GetPrimAtPath(p), UsdTraverseInstanceProxies(kListed)))
                follow(prim, true);
        }
    }
};

/** The prim as usdFilePrims lists it, or null for one an import makes no object from. */
json listed(const UsdPrim& p)
{
    if (isShading(p) || p.IsA<UsdSkelAnimation>() || p.IsA<UsdSkelBlendShape>() || p.IsA<UsdGeomSubset>() || onlyShading(p))
        return {};
    if (const UsdGeomImageable shown(p); shown)
        if (const TfToken purpose = shown.ComputePurpose(); purpose == UsdGeomTokens->proxy || purpose == UsdGeomTokens->guide)
            return {};
    json out{{"path", p.GetPath().GetString()}, {"name", p.GetName().GetString()}, {"type", p.GetTypeName().GetString()}};
    const bool lods = !lodLevels(p).empty();
    json variants = json::array();
    for (const std::string& set : p.GetVariantSets().GetNames())
    {
        // Every level of an LOD group is imported, whichever is selected.
        if (lods && set == "LOD")
            continue;
        const UsdVariantSet vs = p.GetVariantSets().GetVariantSet(set);
        variants.push_back({{"set", set}, {"selection", vs.GetVariantSelection()}, {"variants", vs.GetVariantNames()}});
    }
    if (!variants.empty())
        out["variants"] = std::move(variants);
    if (splits(p))
    {
        json children = json::array();
        for (const UsdPrim& c : p.GetFilteredChildren(kListed))
            if (json e = listed(c); !e.is_null())
                children.push_back(std::move(e));
        if (!children.empty())
            out["children"] = std::move(children);
    }
    return out;
}

struct OpenFile
{
    fs::path path;
    UsdStageRefPtr stage;
};

/** The file usdFilePrims keeps open while a picker shows it. Never destroyed: see stages() in UsdStage.cpp. */
OpenFile& openFile()
{
    static auto* f = new OpenFile;
    return *f;
}
} // namespace

bool splits(const UsdPrim& prim) { return !prim.IsInstance() && !prim.IsA<UsdGeomPointInstancer>() && lodLevels(prim).empty(); }

std::optional<std::vector<SdfPath>> primsLeftOut(const UsdStageRefPtr& stage, const std::vector<std::string>& chosen, std::vector<std::string>& warnings)
{
    Closure c{stage};
    for (const std::string& path : chosen)
    {
        const SdfPath p = SdfPath::IsValidPathString(path) ? SdfPath(path) : SdfPath();
        if (p == SdfPath::AbsoluteRootPath())
            return std::vector<SdfPath>{};
        if (p.IsAbsoluteRootOrPrimPath() && stage->GetPrimAtPath(p))
            c.add(p);
        else
            warnings.push_back("prims: no prim at " + path);
    }
    if (c.whole.empty())
        return std::nullopt;
    c.run();

    std::set<SdfPath> through;
    for (const std::set<SdfPath>* paths : {&c.whole, &c.single})
        for (const SdfPath& p : *paths)
            for (const SdfPath& q : p.GetPrefixes())
                through.insert(q);
    std::vector<SdfPath> out;
    std::vector<UsdPrim> todo{stage->GetPseudoRoot()};
    while (!todo.empty())
    {
        const UsdPrim above = todo.back();
        todo.pop_back();
        for (const UsdPrim& p : above.GetFilteredChildren(kListed))
        {
            // Materials make no objects, and a variant switched later may need them.
            if (c.whole.count(p.GetPath()) || onlyShading(p))
                continue;
            if (!through.count(p.GetPath()))
                out.push_back(p.GetPath());
            else if (splits(p))
                todo.push_back(p);
        }
    }
    return out;
}

void deactivate(const SdfLayerHandle& layer, const std::vector<SdfPath>& paths)
{
    SdfChangeBlock block;
    for (const SdfPath& p : paths)
        if (const SdfPrimSpecHandle spec = SdfCreatePrimInLayer(layer, p))
            spec->SetActive(false);
}

void readVariants(const std::string& command, const json& variants, ImportOptions& opts)
{
    if (!variants.is_object())
        throw CommandError(command + ": variants takes a dict, {'set': 'variant'} or {'/prim/path': {'set': 'variant'}}");
    for (const auto& [key, value] : variants.items())
    {
        if (value.is_string())
            opts.variants[key] = value.get<std::string>();
        else if (value.is_object())
            for (const auto& [set, sel] : value.items())
                if (sel.is_string())
                    opts.primVariants[key][set] = sel.get<std::string>();
    }
}

json filePrims(const Args& a)
{
    if (a.positional.empty() || !a.positional[0].is_string())
        throw CommandError("usdFilePrims: path required");
    const fs::path path = utf8Path(a.positional[0].get<std::string>());
    OpenFile& open = openFile();
    UsdStageRefPtr stage = open.path == path ? open.stage : UsdStageRefPtr();
    if (!stage)
    {
        tasks::Scope scope("Reading " + utf8(path.filename()));
        Diagnostics diag;
        stage = UsdStage::Open(utf8(path), a.get<bool>("loadPayloads", true) ? UsdStage::LoadAll : UsdStage::LoadNone);
        if (!stage)
        {
            const std::vector<std::string> errors = diag.errors();
            throw CommandError("usdFilePrims: can't open " + utf8(path) + (errors.empty() ? std::string() : ": " + errors.front()));
        }
    }
    if (a.get<bool>("keep", false))
        open = {path, stage};

    ImportOptions opts;
    if (a.has("variants"))
        readVariants("usdFilePrims", a.flags["variants"], opts);
    ImportResult r;
    stage->GetSessionLayer()->Clear();
    applyVariants(stage, opts, r);

    json prims = json::array();
    for (const UsdPrim& p : stage->GetPseudoRoot().GetFilteredChildren(kListed))
        if (json e = listed(p); !e.is_null())
            prims.push_back(std::move(e));
    const UsdPrim def = stage->GetDefaultPrim();
    return {{"prims", prims}, {"defaultPrim", def ? def.GetPath().GetString() : std::string()}, {"warnings", r.warnings}};
}

void releaseFilePrims() { openFile() = {}; }
} // namespace lila::usd
