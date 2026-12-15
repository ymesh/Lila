#include "scene/Ink.h"

#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/ObjectSets.h"
#include "scene/SceneIndex.h"

#include <algorithm>
#include <map>

namespace lila::scene::ink
{
namespace
{
constexpr uint32_t kStored = AttrInput | AttrStorable;

AttrDef number(std::string name, std::string shortName, double def, std::string doc, std::optional<double> lo = {},
               std::optional<double> hi = {})
{
    return {.name = std::move(name), .shortName = std::move(shortName), .type = PlugType::Float, .defaultValue = def,
            .flags = kStored | AttrKeyable, .doc = std::move(doc), .minValue = lo, .maxValue = hi};
}

AttrDef toggle(std::string name, std::string shortName, bool def, std::string doc)
{
    return {.name = std::move(name), .shortName = std::move(shortName), .type = PlugType::Bool, .defaultValue = def, .flags = kStored,
            .doc = std::move(doc)};
}

AttrDef text(std::string name, std::string shortName, std::string doc)
{
    return {.name = std::move(name), .shortName = std::move(shortName), .type = PlugType::String, .defaultValue = std::string(),
            .flags = kStored, .doc = std::move(doc)};
}

std::vector<AttrDef> attrs()
{
    std::vector<AttrDef> a(kCount);
    a[kEnabled] = toggle("enabled", "en", true, "Draw this Line Set.");
    a[kPriority] = {.name = "priority", .shortName = "pri", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = kStored,
                    .doc = "Where two Line Sets find the same edge, the lower priority draws it."};
    a[kInclude] = text("include", "inc",
                       "Objects it draws: names, wildcards (* and ?) or object sets, separated by spaces or commas. A parent's name "
                       "takes its children. Empty draws every object.");
    a[kExclude] = text("exclude", "exc", "Objects it leaves out, in the same form as include.");
    a[kOutline] = toggle("outline", "ol", true, "Lines where an object meets the background.");
    a[kContour] = toggle("contour", "ct", true, "Lines where a surface passes in front of another, or of itself.");
    a[kCrease] = toggle("crease", "cr", true, "Lines where the surface folds past creaseAngle.");
    a[kMaterialEdges] = toggle("materialEdges", "me", false, "Lines where one object's material changes.");
    a[kIntersections] = toggle("intersections", "isc", false, "Lines where two objects pass through or touch each other.");
    a[kObjectEdges] = toggle("objectEdges", "oe", false, "Lines on every edge between two objects, touching or not.");
    a[kCreaseAngle] = number("creaseAngle", "ca", 50.0, "Fold between neighbouring surfaces, degrees, that draws a crease.", 0.0, 180.0);
    a[kContourThreshold] = number("contourThreshold", "cth", 0.04,
                                  "Depth gap that draws a contour, as a fraction of the distance from the camera. Lower finds more.", 0.0, 1.0);
    a[kWidth] = number("width", "w", 0.5, "Line width, in widthUnits.", 0.0, 100.0);
    a[kWidthUnits] = {.name = "widthUnits", .shortName = "wu", .type = PlugType::Enum, .defaultValue = int64_t(1), .flags = kStored,
                      .enumNames = {"pixels", "cm"},
                      .doc = "cm makes lines part of the object, thinner further away. Pixels keep them one width at any distance."};
    a[kMaxWidth] = number("maxWidth", "mxw", 6.0, "cm lines: the widest they draw up close, pixels.", 0.5, 100.0);
    a[kInnerWidth] = number("innerWidth", "iw", 0.6, "Width of crease, material and intersection lines, as a fraction of width.", 0.0, 4.0);
    a[kLightThinning] = number("lightThinning", "lt", 0.0, "How much thinner lines get where the light faces the surface. 0 keeps them even.",
                               0.0, 1.0);
    a[kTaperDistance] = number("taperDistance", "td", 0.0, "Distance from the camera, cm, where lines have thinned to taperMin. 0 is off.",
                               0.0);
    a[kTaperMin] = number("taperMin", "tm", 0.3, "Width at taperDistance and beyond, as a fraction.", 0.0, 1.0);
    a[kColor] = {.name = "color", .shortName = "cl", .type = PlugType::Vec3, .defaultValue = glm::dvec3(0.01),
                 .flags = kStored | AttrKeyable | AttrColor, .doc = "Line colour."};
    for (int i = 0; i < 3; ++i)
    {
        a[kColor].childNames[i] = std::string("color") + "RGB"[i];
        a[kColor].childShort[i] = std::string("cl") + "rgb"[i];
    }
    a[kOpacity] = number("opacity", "op", 1.0, "How much the lines cover.", 0.0, 1.0);
    a[kSurfaceTint] = number("surfaceTint", "st", 0.0,
                             "0 draws lines in their colour. 1 darkens the surface under them instead, so a red object gets dark red lines.",
                             0.0, 1.0);
    a[kSurfaceDarken] = number("surfaceDarken", "sd", 0.35, "How dark surfaceTint lines get: what the surface is multiplied by.", 0.0, 1.0);
    a[kWobble] = number("wobble", "wb", 0.0, "Pixels the lines wander, for a hand-drawn look.", 0.0, 20.0);
    a[kWobbleScale] = number("wobbleScale", "ws", 30.0, "Pixels per wave of the wobble.", 1.0, 1000.0);
    a[kStrokes] = toggle("strokes", "sk", false,
                         "Also draw lines found on the meshes themselves as strokes: tapered ends, dashes and hidden lines, and they "
                         "bake to curves (inkBake).");
    a[kStrokeSilhouettes] = toggle("strokeSilhouettes", "ssi", true, "Strokes along silhouettes, following the curved surface between its vertices.");
    a[kStrokeCreases] = toggle("strokeCreases", "scr", true, "Strokes along edges folded past strokeCreaseAngle.");
    a[kStrokeBorders] = toggle("strokeBorders", "sbo", true, "Strokes along open borders.");
    a[kStrokeMarked] = toggle("strokeMarked", "smk", true, "Strokes along edges marked with inkMarkEdges.");
    a[kStrokeCreaseAngle] = number("strokeCreaseAngle", "sca", 40.0, "Fold, degrees, that makes an edge a crease stroke.", 0.0, 180.0);
    a[kStrokeWidth] = number("strokeWidth", "sw", 2.0, "Stroke width, pixels.", 0.0, 100.0);
    a[kStrokeTaper] = number("strokeTaper", "stp", 0.0, "How far from each end strokes thin to a point, as a fraction of their length.", 0.0,
                             0.5);
    a[kHiddenLines] = {.name = "hiddenLines", .shortName = "hl", .type = PlugType::Enum, .defaultValue = int64_t(0), .flags = kStored,
                       .enumNames = {"off", "faint", "dashed"},
                       .doc = "Strokes behind surfaces: hidden, drawn faint, or drawn dashed, as in technical drawings."};
    a[kHiddenOpacity] = number("hiddenOpacity", "ho", 0.3, "Opacity of hidden strokes.", 0.0, 1.0);
    a[kDashLength] = number("dashLength", "dl", 0.0, "Dash length of visible strokes, pixels. 0 draws them solid.", 0.0);
    a[kGapLength] = number("gapLength", "gl", 4.0, "Gap between dashes, pixels.", 0.0);
    const auto group = [&](int first, int last, const char* category) {
        for (int i = first; i <= last; ++i)
            a[size_t(i)].category = category;
    };
    group(kEnabled, kExclude, "Objects");
    group(kOutline, kContourThreshold, "Line Types");
    group(kWidth, kWobbleScale, "Look");
    group(kStrokes, kGapLength, "Strokes");
    a[kStrokes].niceName = "Draw Strokes";
    // Inside the Strokes section the prefix only repeats it.
    a[kStrokeSilhouettes].niceName = "Silhouettes";
    a[kStrokeCreases].niceName = "Creases";
    a[kStrokeBorders].niceName = "Borders";
    a[kStrokeMarked].niceName = "Marked Edges";
    a[kStrokeCreaseAngle].niceName = "Crease Angle";
    a[kStrokeWidth].niceName = "Width";
    a[kStrokeTaper].niceName = "Taper";
    return a;
}

std::vector<std::string> patterns(const std::string& list)
{
    std::vector<std::string> out;
    std::string cur;
    for (char c : list)
    {
        if (c == ' ' || c == ',' || c == ';' || c == '\t' || c == '\n')
        {
            if (!cur.empty())
                out.push_back(std::move(cur));
            cur.clear();
        }
        else
            cur.push_back(c);
    }
    if (!cur.empty())
        out.push_back(std::move(cur));
    return out;
}

/** Whether any pattern names the object, one of its parents, or an object set holding either. */
bool listed(const Graph& g, const std::vector<std::string>& list, NodeId object)
{
    if (list.empty())
        return false;
    for (NodeId id = object; id != kNoNode; id = g.parent(id))
    {
        const Node* n = g.node(id);
        if (!n)
            break;
        for (const std::string& p : list)
            if (nameMatches(p, n->name()))
                return true;
        for (NodeId set : objectSets::setsOf(g, id))
            if (const Node* s = g.node(set))
                for (const std::string& p : list)
                    if (nameMatches(p, s->name()))
                        return true;
    }
    return false;
}

struct Preset
{
    std::map<int, json> values;
};

const std::map<std::string, Preset>& presets()
{
    static const std::map<std::string, Preset> all = {
        {"Toon", {{{kOutline, true}, {kContour, true}, {kCrease, true}, {kMaterialEdges, false}, {kIntersections, true},
                   {kWidth, 1.0}, {kWidthUnits, 1}, {kMaxWidth, 6.0}, {kInnerWidth, 0.5}, {kLightThinning, 0.0}, {kTaperDistance, 0.0},
                   {kSurfaceTint, 0.0}, {kWobble, 0.0}, {kStrokes, false}}}},
        {"Comic", {{{kOutline, true}, {kContour, true}, {kCrease, true}, {kIntersections, true}, {kWidth, 1.2}, {kWidthUnits, 1}, {kMaxWidth, 8.0},
                    {kInnerWidth, 0.45}, {kLightThinning, 0.7}, {kTaperDistance, 3000.0}, {kTaperMin, 0.4}, {kSurfaceTint, 0.0},
                    {kWobble, 0.0}}}},
        {"Technical", {{{kOutline, true}, {kContour, true}, {kCrease, true}, {kMaterialEdges, true}, {kIntersections, true},
                        {kWidth, 1.0}, {kWidthUnits, 0}, {kInnerWidth, 0.7}, {kLightThinning, 0.0}, {kTaperDistance, 0.0},
                        {kWobble, 0.0}, {kStrokes, true}, {kStrokeTaper, 0.0}, {kHiddenLines, 2}, {kStrokeWidth, 1.0}}}},
        {"Sketch", {{{kOutline, true}, {kContour, true}, {kCrease, true}, {kWidth, 0.6}, {kWidthUnits, 1}, {kMaxWidth, 4.0}, {kInnerWidth, 0.7},
                     {kLightThinning, 0.5}, {kSurfaceTint, 0.6}, {kSurfaceDarken, 0.25}, {kWobble, 1.2}, {kWobbleScale, 40.0},
                     {kStrokes, true}, {kStrokeTaper, 0.3}, {kStrokeWidth, 1.6}}}},
        {"Painted", {{{kOutline, true}, {kContour, true}, {kCrease, false}, {kWidth, 0.8}, {kWidthUnits, 1}, {kMaxWidth, 5.0}, {kSurfaceTint, 1.0},
                      {kSurfaceDarken, 0.45}, {kLightThinning, 0.4}, {kWobble, 0.6}}}},
    };
    return all;
}
} // namespace

bool nameMatches(std::string_view pattern, std::string_view name)
{
    size_t p = 0, n = 0, star = std::string_view::npos, mark = 0;
    while (n < name.size())
    {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == name[n]))
        {
            ++p;
            ++n;
        }
        else if (p < pattern.size() && pattern[p] == '*')
        {
            star = p++;
            mark = n;
        }
        else if (star != std::string_view::npos)
        {
            p = star + 1;
            n = ++mark;
        }
        else
            return false;
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}

std::vector<Node*> sets(const Graph& g)
{
    std::vector<Node*> out;
    for (Node* n : sceneIndex::ofType(g, "inkSet"))
        if (n->as<bool>(kEnabled))
            out.push_back(n);
    std::ranges::stable_sort(out, [](const Node* a, const Node* b) {
        const int64_t pa = a->as<int64_t>(kPriority), pb = b->as<int64_t>(kPriority);
        return pa != pb ? pa < pb : a->name() < b->name();
    });
    return out;
}

bool coversAll(const Node& set)
{
    return patterns(set.as<std::string>(kInclude)).empty() && patterns(set.as<std::string>(kExclude)).empty();
}

bool includes(const Graph& g, const Node& set, NodeId object)
{
    const std::vector<std::string> in = patterns(set.as<std::string>(kInclude));
    if (!in.empty() && !listed(g, in, object))
        return false;
    return !listed(g, patterns(set.as<std::string>(kExclude)), object);
}

std::vector<std::string> presetNames()
{
    std::vector<std::string> out;
    for (const auto& [name, p] : presets())
        out.push_back(name);
    return out;
}

void applyPreset(Graph& g, NodeId set, const std::string& preset)
{
    auto it = presets().find(preset);
    const Node* n = g.node(set);
    if (it == presets().end())
        throw std::invalid_argument("no ink preset named " + preset);
    if (!n)
        throw std::invalid_argument("no Line Set");
    for (const auto& [attr, value] : it->second.values)
        ops::execute("setAttr", {{"args", {n->name() + "." + n->type().attrs[size_t(attr)].name, value}}});
}

void registerTypes()
{
    if (types::find("inkSet"))
        return;
    NodeType t;
    t.name = "inkSet";
    t.icon = "brush";
    t.doc = "A Line Set: lines drawn over the shaded scene (outlines, contours, creases, material edges, intersections, mesh "
            "strokes), on which objects, and how they look. The viewport draws them with Ink on, and renders always do.";
    t.ownAttrs = attrs();
    t.create = [] { return std::make_unique<Node>(); };
    types::registerType(std::move(t));
}

void registerCommands()
{
    using T = ArgType;
    if (ops::find("inkSet"))
        return;
    ops::registerCommand({
        .name = "inkSet",
        .doc = "Create a Line Set: the lines Ink draws and on which objects. With existing, returns the first one instead if there "
               "is one. Presets: Toon, Comic, Technical, Sketch, Painted. Returns its name.",
        .flags = {{"name", "n", T::String, nullptr, "Name; made unique."},
                  {"preset", "p", T::String, nullptr, "Set its look from a preset."},
                  {"include", "inc", T::String, nullptr, "Objects it draws: names, wildcards or object sets. Empty is every object."},
                  {"existing", "e", T::Bool, false, "Return the first Line Set if there is one, rather than making another."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            if (a.has("preset") && !presets().contains(a.get<std::string>("preset")))
                throw CommandError("inkSet: no preset named " + a.get<std::string>("preset"));
            std::string name;
            if (a.get<bool>("existing", false))
                if (const std::vector<Node*> all = sets(g); !all.empty())
                    name = all.front()->name();
            if (name.empty())
                name = ops::execute("createNode", {{"args", {"inkSet"}}, {"name", a.get<std::string>("name", "lineSet")}}).get<std::string>();
            Node* n = g.find(name);
            if (!n)
                throw CommandError("inkSet: no Line Set made");
            if (a.has("include"))
                ops::execute("setAttr", {{"args", {name + ".include", a.get<std::string>("include")}}});
            if (a.has("preset"))
            {
                try
                {
                    applyPreset(g, n->id(), a.get<std::string>("preset"));
                }
                catch (const std::invalid_argument& e)
                {
                    throw CommandError(std::string("inkSet: ") + e.what());
                }
            }
            return name;
        },
    });
    ops::registerCommand({
        .name = "inkInclude",
        .doc = "Put objects in a Line Set or take them out, by name in its include and exclude lists. Returns whether each is in it now.",
        .positionalDoc = "objects",
        .flags = {{"set", "s", T::String, nullptr, "The Line Set."}, {"on", "o", T::Bool, true, "In (true) or out (false)."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node* set = g.find(a.get<std::string>("set", ""));
            if (!set || set->type().name != "inkSet")
                throw CommandError("inkInclude: give set= a Line Set");
            const bool on = a.get<bool>("on", true);
            json out = json::object();
            for (const std::string& o : a.objects())
            {
                Node* n = g.find(o);
                if (!n)
                    throw CommandError("inkInclude: no node named '" + o + "'");
                std::vector<std::string> in = patterns(set->as<std::string>(kInclude)), ex = patterns(set->as<std::string>(kExclude));
                const std::string name = n->name();
                const auto join = [](const std::vector<std::string>& list) {
                    std::string s;
                    for (const std::string& p : list)
                        s += (s.empty() ? "" : " ") + p;
                    return s;
                };
                if (on)
                {
                    std::erase(ex, name);
                    if (!in.empty() && !listed(g, in, n->id()))
                        in.push_back(name);
                }
                else
                {
                    // Emptying the include list would take in every object, so the last name stays and the exclude list wins.
                    if (in.size() != 1 || in[0] != name)
                        std::erase(in, name);
                    const bool stillIn = (in.empty() || listed(g, in, n->id())) && !listed(g, ex, n->id());
                    if (stillIn)
                        ex.push_back(name);
                }
                ops::execute("setAttr", {{"args", {set->name() + ".include", join(in)}}});
                ops::execute("setAttr", {{"args", {set->name() + ".exclude", join(ex)}}});
                out[n->path()] = includes(g, *set, n->id());
            }
            return out;
        },
    });
    ops::registerCommand({
        .name = "inkObject",
        .doc = "An object's own ink: no lines, a width scale, or a colour over its Line Sets'. With no flag, returns each object's "
               "settings.",
        .positionalDoc = "objects",
        .flags = {{"lines", "l", T::Bool, nullptr, "Off draws no lines on it."},
                  {"width", "w", T::Float, nullptr, "Scales its lines' width."},
                  {"color", "c", T::Vec3, nullptr, "Its lines' colour, linear."},
                  {"colorMix", "cm", T::Float, nullptr, "How much color replaces the Line Set's colour, 0 to 1. Setting color alone makes it 1."},
                  {"clear", "clr", T::Bool, false, "Remove its overrides."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            std::vector<Node*> nodes;
            for (const std::string& o : a.objects())
            {
                Node* n = g.find(o);
                if (!n)
                    throw CommandError("inkObject: no node named '" + o + "'");
                nodes.push_back(n);
            }
            const auto attrIndex = [](const Node& n, const char* name) { return n.type().attrIndex(name); };
            const bool change = a.has("lines") || a.has("width") || a.has("color") || a.has("colorMix") || a.get<bool>("clear", false);
            json out = json::object();
            for (Node* n : nodes)
            {
                if (!change)
                {
                    json o = json::object();
                    const int l = attrIndex(*n, kObjectLines), w = attrIndex(*n, kObjectWidth), c = attrIndex(*n, kObjectColor),
                              m = attrIndex(*n, kObjectColorMix);
                    o["lines"] = l < 0 || n->as<bool>(l);
                    o["width"] = w < 0 ? 1.0 : n->as<double>(w);
                    const glm::dvec3 col = c < 0 ? glm::dvec3(0.0) : n->as<glm::dvec3>(c);
                    o["color"] = json::array({col.x, col.y, col.z});
                    o["colorMix"] = m < 0 ? 0.0 : n->as<double>(m);
                    out[n->path()] = o;
                    continue;
                }
                if (a.get<bool>("clear", false))
                {
                    for (const char* name : {kObjectLines, kObjectWidth, kObjectColor, kObjectColorMix})
                        if (const int i = attrIndex(*n, name); i >= 0)
                            g.deleteAttr({n->id(), i});
                    continue;
                }
                const auto ensure = [&](const char* name, AttrDef def) {
                    if (attrIndex(*n, name) < 0)
                        g.addAttr(n->id(), std::move(def));
                };
                ensure(kObjectLines, {.name = kObjectLines, .type = PlugType::Bool, .defaultValue = true, .flags = kStored,
                                      .doc = "Ink: draw this object's lines."});
                ensure(kObjectWidth, {.name = kObjectWidth, .type = PlugType::Float, .defaultValue = 1.0, .flags = kStored | AttrKeyable,
                                      .doc = "Ink: scales this object's line width.", .minValue = 0.0});
                AttrDef color{.name = kObjectColor, .type = PlugType::Vec3, .defaultValue = glm::dvec3(0.0),
                              .flags = kStored | AttrKeyable | AttrColor, .doc = "Ink: this object's line colour."};
                for (int i = 0; i < 3; ++i)
                    color.childNames[i] = std::string(kObjectColor) + "RGB"[i];
                ensure(kObjectColor, std::move(color));
                ensure(kObjectColorMix, {.name = kObjectColorMix, .type = PlugType::Float, .defaultValue = 0.0, .flags = kStored | AttrKeyable,
                                         .doc = "Ink: how much inkColor replaces the Line Set's colour.", .minValue = 0.0, .maxValue = 1.0});
                const auto set = [&](const char* attr, json value) { ops::execute("setAttr", {{"args", {n->name() + "." + attr, value}}}); };
                if (a.has("lines"))
                    set(kObjectLines, a.get<bool>("lines"));
                if (a.has("width"))
                    set(kObjectWidth, a.get<double>("width"));
                if (a.has("color"))
                {
                    const json& c = a.flags["color"];
                    if (!c.is_array() || c.size() != 3)
                        throw CommandError("inkObject: color takes three numbers");
                    set(kObjectColor, c);
                    if (!a.has("colorMix"))
                        set(kObjectColorMix, 1.0);
                }
                if (a.has("colorMix"))
                    set(kObjectColorMix, a.get<double>("colorMix"));
            }
            return change ? json() : out;
        },
    });
}
} // namespace lila::scene::ink
