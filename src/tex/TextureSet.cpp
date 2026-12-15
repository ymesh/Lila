#include "tex/TextureSet.h"

#include "scene/Graph.h"
#include "scene/Materials.h"
#include "scene/Node.h"
#include "tex/Layers.h"
#include "tex/PageStore.h"
#include "tex/PaintStrokes.h"

#include <algorithm>
#include <deque>
#include <mutex>
#include <stdexcept>

namespace lila::tex
{
using scene::Node;
using scene::NodeId;

namespace
{

int attr(const Node& n, const char* name) { return n.type().attrIndex(name); }

class TextureSetNode final : public Node
{
};

bool knownBits(int b) { return b == 8 || b == 16 || b == 32; }
} // namespace

const Channel* SetSettings::channel(std::string_view name) const
{
    for (const Channel& c : channels)
        if (c.name == name)
            return &c;
    return nullptr;
}

std::pair<int, int> SetSettings::tileSize(const Tile& t) const { return {t.width > 0 ? t.width : width, t.height > 0 ? t.height : height}; }

json SetSettings::toJson() const
{
    json ch = json::array();
    for (const Channel& c : channels)
    {
        json o = {{"name", c.name}, {"type", portTypeName(c.type)}, {"bits", c.bits}};
        if (!c.suffix.empty())
            o["suffix"] = c.suffix;
        if (c.colorSpace != "linear")
            o["colorSpace"] = c.colorSpace;
        ch.push_back(o);
    }
    json tl = json::array();
    for (const Tile& t : tiles)
    {
        json o = {{"udim", t.udim}};
        if (t.width > 0)
            o["width"] = t.width;
        if (t.height > 0)
            o["height"] = t.height;
        tl.push_back(o);
    }
    return {{"channels", ch},         {"width", width},           {"height", height},           {"tiles", tl},
            {"normalConvention", normalConvention}, {"bakeProject", bakeProject}, {"exportPreset", exportPreset},
            {"heightDepth", heightDepth},   {"uvWidth", uvWidth},       {"uvHeight", uvHeight},       {"normalFromHeight", normalFromHeight},
            {"normalFade", normalFade},     {"heightSource", heightSource}, {"faceGroups", faceGroups},
            {"projectionViews", projectionViews}, {"tileable", tileable}};
}

SetSettings SetSettings::fromJson(const json& j)
{
    if (!j.is_object())
        throw std::invalid_argument("texture set settings must be an object");
    SetSettings s = makeDefault();
    try
    {
        if (j.contains("channels"))
        {
            s.channels.clear();
            for (const json& c : j["channels"])
            {
                Channel ch;
                ch.name = c.at("name").get<std::string>();
                if (!gn::validIdentifier(ch.name))
                    throw std::invalid_argument("channel name '" + ch.name + "' isn't an identifier");
                if (!parsePortType(c.value("type", "gray"), &ch.type) || ch.type == PortType::Material)
                    throw std::invalid_argument("channel " + ch.name + ": bad type " + c.value("type", ""));
                ch.bits = c.value("bits", 8);
                if (!knownBits(ch.bits))
                    throw std::invalid_argument("channel " + ch.name + ": bits must be 8, 16 or 32");
                if (s.channel(ch.name))
                    throw std::invalid_argument("channel " + ch.name + " is listed twice");
                ch.suffix = c.value("suffix", std::string());
                ch.colorSpace = c.value("colorSpace", std::string("linear"));
                if (ch.colorSpace != "linear" && ch.colorSpace != "srgb")
                    throw std::invalid_argument("channel " + ch.name + ": colorSpace must be linear or srgb");
                s.channels.push_back(ch);
            }
        }
        s.width = j.value("width", s.width);
        s.height = j.value("height", s.height);
        if (s.width < 1 || s.height < 1 || s.width > 32768 || s.height > 32768)
            throw std::invalid_argument("resolution must be 1 to 32768");
        if (j.contains("tiles"))
        {
            s.tiles.clear();
            for (const json& t : j["tiles"])
            {
                Tile tile;
                tile.udim = t.is_number() ? t.get<int>() : t.value("udim", 1001);
                if (t.is_object())
                {
                    tile.width = t.value("width", 0);
                    tile.height = t.value("height", 0);
                }
                if (tile.udim < 1001 || tile.udim > 1999)
                    throw std::invalid_argument("UDIM " + std::to_string(tile.udim) + " is out of range");
                s.tiles.push_back(tile);
            }
            if (s.tiles.empty())
                s.tiles.push_back({});
        }
        s.normalConvention = j.value("normalConvention", s.normalConvention);
        if (s.normalConvention != "opengl" && s.normalConvention != "directx")
            throw std::invalid_argument("normalConvention must be opengl or directx");
        s.bakeProject = j.value("bakeProject", s.bakeProject);
        s.exportPreset = j.value("exportPreset", s.exportPreset);
        s.heightDepth = j.value("heightDepth", s.heightDepth);
        s.uvWidth = j.value("uvWidth", s.uvWidth);
        s.uvHeight = j.value("uvHeight", s.uvHeight);
        if (!(s.heightDepth >= 0.0) || !(s.uvWidth > 0.0) || !(s.uvHeight > 0.0))
            throw std::invalid_argument("heightDepth must be 0 or more, uvWidth and uvHeight more than 0");
        s.normalFromHeight = j.value("normalFromHeight", s.normalFromHeight);
        s.normalFade = std::clamp(j.value("normalFade", s.normalFade), 0.0, 90.0);
        s.heightSource = j.value("heightSource", s.heightSource);
        s.faceGroups = j.value("faceGroups", json::object());
        s.projectionViews = j.value("projectionViews", json::object());
        s.tileable = j.value("tileable", false);
        if (!s.faceGroups.is_object())
            throw std::invalid_argument("faceGroups must be an object of name: {mesh, faces}");
        if (s.heightSource != "channel" && s.heightSource != "mesh")
            throw std::invalid_argument("heightSource must be channel or mesh");
    }
    catch (const json::exception& e)
    {
        throw std::invalid_argument(std::string("bad texture set settings: ") + e.what());
    }
    return s;
}

SetSettings SetSettings::makeDefault()
{
    SetSettings s;
    s.channels = {{"baseColor", PortType::Color, 8}, {"roughness", PortType::Gray, 8}, {"metallic", PortType::Gray, 8}, {"normal", PortType::Color, 8},
                  {"height", PortType::Gray, 16},    {"ao", PortType::Gray, 8},         {"emissive", PortType::Color, 8}};
    return s;
}

void registerTypes()
{
    if (scene::types::find(kTextureSetType))
        return;
    scene::NodeType t;
    t.name = kTextureSetType;
    t.icon = "texture";
    t.doc = "A texture set: the texture graph and the channels, tiles and export preset its maps are made with.";
    t.ownAttrs = {{.name = "graph", .type = scene::PlugType::String, .defaultValue = std::string(),
                   .flags = scene::AttrInput | scene::AttrStorable | scene::AttrHidden, .doc = "Texture graph, JSON."},
                  {.name = "settings", .type = scene::PlugType::String, .defaultValue = std::string(),
                   .flags = scene::AttrInput | scene::AttrStorable | scene::AttrHidden, .doc = "Channels, tiles, normal convention, bake project, export preset; JSON."},
                  {.name = paint::kPaintAttr, .type = scene::PlugType::Data, .defaultValue = scene::DataPtr(),
                   .flags = scene::AttrInput | scene::AttrStorable | scene::AttrHidden, .doc = "Paint buffers: stroke records and flattened pixels."}};
    paint::registerDataKind();
    store::install();
    t.create = [] { return std::make_unique<TextureSetNode>(); };
    scene::types::registerType(std::move(t));
}

Node* findSet(scene::Graph& g, std::string_view name)
{
    for (NodeId id : g.findAll(name))
        if (Node* n = g.node(id); n->type().name == kTextureSetType)
            return n;
    return nullptr;
}

std::vector<std::string> setNames(scene::Graph& g)
{
    std::vector<std::string> out;
    for (NodeId id : g.nodes())
        if (g.node(id)->type().name == kTextureSetType)
            out.push_back(g.node(id)->name());
    return out;
}

std::string setForMaterial(scene::Graph& g, std::string_view material)
{
    Node* m = scene::materials::find(g, material);
    if (!m)
        return {};
    for (const std::string& set : scene::materials::textureSetsUsed(*m))
        if (findSet(g, set))
            return set;
    return {};
}

std::vector<std::string> materialsUsing(scene::Graph& g, std::string_view set)
{
    std::vector<std::string> out;
    for (NodeId id : g.nodes())
        if (Node* m = g.node(id); m->type().isA("material"))
        {
            const std::vector<std::string> used = scene::materials::textureSetsUsed(*m);
            if (std::ranges::find(used, set) != used.end())
                out.push_back(m->name());
        }
    return out;
}

void assignSet(scene::Graph& g, std::string_view set, const std::vector<std::string>& materials)
{
    for (const std::string& name : materials)
    {
        Node* m = scene::materials::find(g, name);
        if (!m)
            throw std::invalid_argument(name + " is not a material");
        g.setValue({m->id(), scene::material::kTextureSet, -1}, std::string(set));
    }
}

std::string defaultSetName(std::string_view material)
{
    for (std::string_view prefix : {"MI_", "M_"})
        if (material.size() > prefix.size() && material.starts_with(prefix))
        {
            material.remove_prefix(prefix.size());
            break;
        }
    return std::string(material) + "Tex";
}

Graph readGraph(const Node& set)
{
    const std::string& def = set.as<std::string>(attr(set, "graph"));
    if (def.empty())
        return Graph::makeMaterial(set.name());
    try
    {
        return Graph::fromJson(json::parse(def));
    }
    catch (const json::exception& e)
    {
        throw std::invalid_argument(set.path() + ": " + e.what());
    }
}

std::shared_ptr<const StackState> readStack(const Node& set)
{
    struct Entry
    {
        std::string graph, settings, name;
        std::shared_ptr<const StackState> state;
    };
    static std::mutex mutex;
    static std::deque<Entry> entries;
    constexpr size_t kKept = 6;
    const std::string& graph = set.as<std::string>(attr(set, "graph"));
    const std::string& settings = set.as<std::string>(attr(set, "settings"));
    {
        std::scoped_lock lock(mutex);
        for (const Entry& e : entries)
            if (e.graph == graph && e.settings == settings && e.name == set.name())
                return e.state;
    }
    auto state = std::make_shared<const StackState>(readStack(readGraph(set), readSettings(set)));
    std::scoped_lock lock(mutex);
    entries.push_front({graph, settings, set.name(), state});
    if (entries.size() > kKept)
        entries.pop_back();
    return state;
}

SetSettings readSettings(const Node& set)
{
    const std::string& def = set.as<std::string>(attr(set, "settings"));
    if (def.empty())
        return SetSettings::makeDefault();
    try
    {
        return SetSettings::fromJson(json::parse(def));
    }
    catch (const json::exception& e)
    {
        throw std::invalid_argument(set.path() + ": " + e.what());
    }
}

size_t setStamp(const Node& set)
{
    const size_t graph = std::hash<std::string>{}(set.as<std::string>(attr(set, "graph")));
    return graph ^ (std::hash<std::string>{}(set.as<std::string>(attr(set, "settings"))) + 0x9e3779b97f4a7c15ull + (graph << 6) + (graph >> 2));
}

GraphAddress splitAddress(std::string_view address)
{
    const size_t slash = address.find('/');
    if (slash == std::string_view::npos)
        return {std::string(address), {}};
    return {std::string(address.substr(0, slash)), std::string(address.substr(slash + 1))};
}

std::string joinAddress(std::string_view set, std::string_view group)
{
    return group.empty() ? std::string(set) : std::string(set) + "/" + std::string(group);
}

bool hasGraphAt(scene::Graph& g, std::string_view address)
{
    const GraphAddress at = splitAddress(address);
    const Node* set = findSet(g, at.set);
    if (!set || at.group.empty())
        return set != nullptr;
    try
    {
        return readGraph(*set).subgroups.contains(at.group);
    }
    catch (const std::exception&)
    {
        return false;
    }
}

Graph readGraphAt(scene::Graph& g, std::string_view address, Node** setOut)
{
    const GraphAddress at = splitAddress(address);
    Node* set = findSet(g, at.set);
    if (!set)
        throw std::invalid_argument("no texture set named '" + at.set + "'");
    if (setOut)
        *setOut = set;
    Graph top = readGraph(*set);
    if (at.group.empty())
        return top;
    auto it = top.subgroups.find(at.group);
    if (it == top.subgroups.end())
        throw std::invalid_argument(at.set + " has no node group named '" + at.group + "'");
    Graph sub = Graph::fromJson(it->second);
    sub.name = at.group;
    for (auto& [name, def] : top.subgroups)
        sub.subgroups.try_emplace(name, def);
    return sub;
}

void writeGraphAt(scene::Graph& g, std::string_view address, const Graph& graph)
{
    const GraphAddress at = splitAddress(address);
    Node* set = findSet(g, at.set);
    if (!set)
        throw std::invalid_argument("no texture set named '" + at.set + "'");
    if (at.group.empty())
    {
        writeGraph(g, *set, graph);
        return;
    }
    Graph top = readGraph(*set);
    Graph own = graph;
    top.subgroups = std::move(own.subgroups);
    own.subgroups.clear();
    gn::pruneTies(own.ties, own.links);
    std::vector<std::string> names;
    for (const GNode& n : own.nodes)
        names.push_back(n.name);
    gn::pruneFrames(own.frames, names);
    top.subgroups[at.group] = own.toJson();
    writeGraph(g, *set, top);
}

void writeGraph(scene::Graph& g, Node& set, const Graph& graph)
{
    if (graph.ties.empty() && graph.frames.empty())
    {
        g.setValue({set.id(), attr(set, "graph"), -1}, graph.toJson().dump());
        return;
    }
    Graph pruned = graph;
    gn::pruneTies(pruned.ties, pruned.links);
    std::vector<std::string> names;
    for (const GNode& n : pruned.nodes)
        names.push_back(n.name);
    gn::pruneFrames(pruned.frames, names);
    g.setValue({set.id(), attr(set, "graph"), -1}, pruned.toJson().dump());
}

void writeSettings(scene::Graph& g, Node& set, const SetSettings& settings)
{
    g.setValue({set.id(), attr(set, "settings"), -1}, settings.toJson().dump());
}

ChannelList extraChannels(const SetSettings& s)
{
    ChannelList out;
    for (const Channel& c : s.channels)
        if (std::none_of(standardChannels().begin(), standardChannels().end(), [&](const auto& sc) { return sc.first == c.name; }))
            out.emplace_back(c.name, c.type);
    return out;
}

std::vector<OutputRequest> channelRequests(const Graph& g, const SetSettings& s)
{
    std::vector<std::pair<std::string, PortType>> channels;
    for (const Channel& c : s.channels)
        channels.emplace_back(c.name, c.type);
    return materialRequests(g, channels);
}

std::pair<int, int> udimOrigin(int udim) { return {(udim - 1001) % 10, (udim - 1001) / 10}; }
} // namespace lila::tex
