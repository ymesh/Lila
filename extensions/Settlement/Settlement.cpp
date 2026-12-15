// Settlement: the Settlement geometry node, streets, lots and building envelopes laid out inside an outline on any ground.
// Every tool and command builds a group around this node.

#include "Settlement.h"
#include "SettlementTerrain.h"
#include "Generators.h"

#include <lila/Events.h>
#include <lila/Extension.h>
#include <lila/GeometryNodes.h>
#include <lila/Graph.h>
#include <lila/Log.h>
#include <lila/Profile.h>
#include <lila/SceneFile.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <thread>

#include <zstd.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace lila;

namespace settlement
{
namespace
{
using gn::ExecContext;
using gn::Geometry;
using gn::GeometryPtr;
using Socket = gn::SocketType;

gn::SocketDecl in(std::string id, Socket t, gn::json def, std::string doc)
{
    return {.id = std::move(id), .type = t, .defaultValue = std::move(def), .doc = std::move(doc)};
}

gn::SocketDecl in(std::string id, Socket t, gn::json def, std::string doc, std::optional<double> lo, std::optional<double> hi = std::nullopt)
{
    gn::SocketDecl s = in(std::move(id), t, std::move(def), std::move(doc));
    s.min = lo;
    s.max = hi;
    return s;
}

gn::SocketDecl geoSocket(std::string id, std::string doc) { return {.id = std::move(id), .type = Socket::Geometry, .doc = std::move(doc)}; }

struct Chain
{
    std::vector<glm::dvec3> pts;
    bool closed = false;
    int kind = 0;       // 0 street or outline, 1 road, 2 water, 3 exclusion: the int edge attributes road, water, exclude
    double width = 0.0; // the float edge attribute width, for water
};

/** Loose edges chained into lines and loops; a chain takes its kind from its first edge. */
std::vector<Chain> chains(const geo::Mesh& m)
{
    std::vector<Chain> out;
    std::map<geo::Index, std::vector<geo::Index>> at;
    std::vector<geo::Index> loose;
    for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
        if (m.edgeValid(e) && m.edgeFaceCount(e) == 0)
        {
            loose.push_back(e);
            for (int k = 0; k < 2; ++k)
                at[m.edgePoint(e, k)].push_back(e);
        }
    std::vector<char> used(m.edgeCapacity(), 0);
    const std::span<const int32_t> road = m.edgeAttrs().get<int32_t>("road");
    const std::span<const int32_t> water = m.edgeAttrs().get<int32_t>("water");
    const std::span<const int32_t> exclude = m.edgeAttrs().get<int32_t>("exclude");
    const std::span<const float> width = m.edgeAttrs().get<float>("width");
    auto walk = [&](geo::Index start, geo::Index e) {
        Chain c;
        if (e < exclude.size() && exclude[e])
            c.kind = 3;
        else if (e < water.size() && water[e])
            c.kind = 2;
        else if (e < road.size() && road[e])
            c.kind = 1;
        if (e < width.size())
            c.width = width[e];
        c.pts.push_back(m.position(start));
        geo::Index p = start;
        while (e != geo::kInvalid && !used[e])
        {
            used[e] = 1;
            p = m.edgeOtherPoint(e, p);
            if (p == start)
            {
                c.closed = true;
                break;
            }
            c.pts.push_back(m.position(p));
            e = geo::kInvalid;
            if (const auto& next = at[p]; next.size() == 2)
                for (geo::Index n : next)
                    if (!used[n])
                        e = n;
        }
        if (c.pts.size() >= 2)
            out.push_back(std::move(c));
    };
    for (const auto& [p, edges] : at)
        if (edges.size() != 2)
            for (geo::Index e : edges)
                if (!used[e])
                    walk(p, e);
    for (geo::Index e : loose)
        if (!used[e])
            walk(m.edgePoint(e, 0), e);
    return out;
}

std::vector<Vec2> flatPoints(const std::vector<glm::dvec3>& pts)
{
    std::vector<Vec2> out;
    for (const glm::dvec3& p : pts)
        out.push_back({p.x, p.z});
    return out;
}

uint64_t mixKey(uint64_t h, uint64_t v) { return (h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2))) * 1099511628211ull; }
uint64_t mixKey(uint64_t h, double v)
{
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof bits);
    return mixKey(h, bits);
}
uint64_t mixPts(uint64_t h, std::span<const Vec2> pts)
{
    h = mixKey(h, uint64_t(pts.size()));
    for (const Vec2& p : pts)
        h = mixKey(mixKey(h, p.x), p.y);
    return h;
}

/** A mesh's points and faces as a key: the ground and walkable meshes' shape, whatever their other attributes say. */
uint64_t meshShapeKey(const gn::Geometry& g)
{
    uint64_t h = 0x5E77;
    if (!g.mesh)
        return h;
    const geo::Mesh& m = *g.mesh;
    h = mixKey(mixKey(h, uint64_t(m.pointCapacity())), uint64_t(m.numFaces()));
    for (geo::Index p = 0; p < m.pointCapacity(); ++p)
        if (m.pointValid(p))
        {
            const glm::dvec3 q = m.position(p);
            h = mixKey(mixKey(mixKey(h, q.x), q.y), q.z);
        }
    return h;
}

/** Everything the layout and its meshes are made from: the site, every value input, the ground's and walkable mesh's shape. */
uint64_t execKey(ExecContext& c, const Site& site, double planeY)
{
    uint64_t h = mixKey(uint64_t(0xC17E), planeY);
    h = mixPts(h, site.outline);
    for (const auto* lines : {&site.streets, &site.roads})
        for (const std::vector<Vec2>& s : *lines)
            h = mixPts(h, s);
    for (const WaterLine& w : site.water)
        h = mixKey(mixPts(h, w.pts), w.width);
    h = mixKey(mixPts(h, site.attractors), uint64_t(site.hasCenter));
    for (const Exclusion& x : site.exclusions)
        h = mixKey(mixPts(h, x.pts), x.margin);
    for (const gn::SocketDecl& s : c.decl.sockets.inputs)
        switch (s.type)
        {
        case Socket::String: h = mixKey(h, uint64_t(std::hash<std::string>{}(c.s(s.id)))); break;
        case Socket::Float: h = mixKey(h, c.f(s.id)); break;
        case Socket::Int: h = mixKey(h, uint64_t(c.i(s.id))); break;
        case Socket::Bool: h = mixKey(h, uint64_t(c.b(s.id))); break;
        default: break;
        }
    h = mixKey(h, meshShapeKey(*c.geometry("ground")));
    return mixKey(h, meshShapeKey(*c.geometry("walkable")));
}

/** Each node's last meshes by execKey: a terrain whose paint or masks changed (not its shape) gives the same settlement. */
struct ExecCache
{
    struct Entry
    {
        uint64_t key = 0;
        uint64_t fileKey = 0; // the key of its file in a saved scene's cache: execKey, the parts made, this build
        Parts parts;
        GeometryPtr joined;
    };
    std::mutex lock;
    std::map<uint64_t, Entry> entries; // by node
};
ExecCache& execCache()
{
    static ExecCache c;
    return c;
}

/** The Settlement module on disk (file, size, time): meshes a different build of it made are not trusted. */
uint64_t buildId()
{
    static const uint64_t id = [] {
        std::string who = "settlement";
#ifdef _WIN32
        HMODULE self = nullptr;
        wchar_t file[MAX_PATH] = {};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&buildId), &self) &&
            GetModuleFileNameW(self, file, MAX_PATH))
        {
            std::error_code ec;
            const std::filesystem::path p(file);
            who += "|" + p.filename().string() + "|" + std::to_string(std::filesystem::file_size(p, ec)) + "|" +
                   std::to_string(std::filesystem::last_write_time(p, ec).time_since_epoch().count());
        }
#endif
        return uint64_t(std::hash<std::string>{}(who));
    }();
    return id;
}

/**
 * A saved scene keeps its settlements' meshes beside it, one file per settlement named by its key, so opening it again
 * reads them instead of laying the town out again.
 */
std::filesystem::path diskCacheDir(const std::filesystem::path& sceneFile) { return sceneFile.parent_path() / (sceneFile.stem().string() + "_cache") / "settlement"; }
std::filesystem::path diskCacheFile(const std::filesystem::path& sceneFile, uint64_t fileKey)
{
    return diskCacheDir(sceneFile) / std::format("{:016x}.bin", fileKey);
}

constexpr const char* kPartNames[] = {"streets", "lots", "buildings", "water", "levels", "ground"};
/** A cache file: this magic, the raw size, then the parts as CBOR (gn::toBytes), zstd compressed. */
constexpr char kCacheMagic[8] = {'L', 'I', 'L', 'A', 'S', 'T', 'L', '1'};
GeometryPtr& partOf(Parts& p, size_t k)
{
    GeometryPtr* all[] = {&p.streets, &p.lots, &p.buildings, &p.water, &p.levels, &p.ground};
    return *all[k];
}

/** The meshes the scene being opened saved for fileKey, if it did. */
std::optional<ExecCache::Entry> readDiskCache(uint64_t fileKey)
{
    LILA_ZONE();

    const std::filesystem::path& sceneFile = lila::io::loadingPath();
    if (sceneFile.empty())
        return std::nullopt;
    const std::filesystem::path file = diskCacheFile(sceneFile, fileKey);
    std::error_code ec;
    if (!std::filesystem::exists(file, ec))
        return std::nullopt;
    try
    {
        std::ifstream f(file, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        uint64_t rawSize = 0;
        if (bytes.size() < 16 || std::memcmp(bytes.data(), kCacheMagic, 8) != 0)
            throw std::runtime_error("it is not a settlement cache");
        std::memcpy(&rawSize, bytes.data() + 8, 8);
        std::vector<uint8_t> raw(rawSize);
        const size_t n = ZSTD_decompress(raw.data(), raw.size(), bytes.data() + 16, bytes.size() - 16);
        if (ZSTD_isError(n) || n != raw.size())
            throw std::runtime_error("it is damaged");
        const json doc = gn::fromBytes(raw);
        if (doc.value("key", uint64_t(0)) != fileKey)
            throw std::runtime_error("it holds another settlement");
        ExecCache::Entry e;
        e.fileKey = fileKey;
        for (size_t k = 0; k < std::size(kPartNames); ++k)
            partOf(e.parts, k) = gn::geometryFromJson(doc.at("parts").at(kPartNames[k]));
        return e;
    }
    catch (const std::exception& ex)
    {
        lila::log::info("Settlement: {} can't be read ({}), so the settlement is laid out again", file.generic_string(), ex.what());
        return std::nullopt;
    }
}

/** The cache write that follows a save. Its code is this library's, so it is joined before Settlement unloads. */
std::mutex gWriterMutex;
struct Writer : std::thread
{
    using std::thread::operator=;
    ~Writer()
    {
        if (joinable())
            join();
    }
} gWriter;

/** Writes the meshes of the saved scene's settlements that its cache lacks, and drops files no settlement of it uses. */
void writeDiskCache(const std::filesystem::path& sceneFile)
{
    LILA_ZONE();

    std::vector<ExecCache::Entry> live;
    {
        ExecCache& cache = execCache();
        std::lock_guard lock(cache.lock);
        const scene::Graph& g = scene::Graph::current();
        for (const auto& [owner, e] : cache.entries)
            if (g.node(scene::NodeId(owner)))
                live.push_back(e);
    }
    const std::filesystem::path dir = diskCacheDir(sceneFile);
    std::error_code ec;
    std::set<std::filesystem::path> keep;
    for (const ExecCache::Entry& e : live)
        keep.insert(diskCacheFile(sceneFile, e.fileKey).filename());
    if (std::filesystem::is_directory(dir, ec))
        for (const auto& f : std::filesystem::directory_iterator(dir, ec))
            if (f.path().extension() == ".bin" && !keep.contains(f.path().filename()))
                std::filesystem::remove(f.path(), ec);
    std::erase_if(live, [&](const ExecCache::Entry& e) { return std::filesystem::exists(diskCacheFile(sceneFile, e.fileKey), ec); });
    if (live.empty())
        return;
    std::lock_guard lock(gWriterMutex);
    if (gWriter.joinable())
        gWriter.join();
    // The meshes are immutable and shared, so encoding them runs while the user carries on.
    gWriter = std::thread([sceneFile, live = std::move(live)] {
        for (const ExecCache::Entry& e : live)
        {
            const std::filesystem::path file = diskCacheFile(sceneFile, e.fileKey);
            try
            {
                json parts = json::object();
                for (size_t k = 0; k < std::size(kPartNames); ++k)
                {
                    Parts p = e.parts;
                    const GeometryPtr& part = partOf(p, k);
                    parts[kPartNames[k]] = part ? gn::geometryToJson(*part) : json::object();
                }
                const std::vector<uint8_t> raw = gn::toBytes({{"key", e.fileKey}, {"parts", std::move(parts)}});
                ZSTD_CCtx* z = ZSTD_createCCtx();
                ZSTD_CCtx_setParameter(z, ZSTD_c_compressionLevel, 3);
                ZSTD_CCtx_setParameter(z, ZSTD_c_nbWorkers, int(std::max(1u, std::thread::hardware_concurrency() / 2)));
                std::string bytes(16 + ZSTD_compressBound(raw.size()), '\0');
                const size_t n = ZSTD_compress2(z, bytes.data() + 16, bytes.size() - 16, raw.data(), raw.size());
                ZSTD_freeCCtx(z);
                if (ZSTD_isError(n))
                    throw std::runtime_error(ZSTD_getErrorName(n));
                std::memcpy(bytes.data(), kCacheMagic, 8);
                const uint64_t rawSize = raw.size();
                std::memcpy(bytes.data() + 8, &rawSize, 8);
                bytes.resize(16 + n);
                std::filesystem::create_directories(file.parent_path());
                std::filesystem::path temp = file;
                temp += ".tmp";
                {
                    std::ofstream f(temp, std::ios::binary | std::ios::trunc);
                    f.write(bytes.data(), std::streamsize(bytes.size()));
                    if (!f)
                        throw std::runtime_error("can't write it");
                }
                std::filesystem::rename(temp, file);
            }
            catch (const std::exception& ex)
            {
                lila::log::warn("Settlement: the settlement cache {} wasn't written ({}); the scene opens without it", file.generic_string(), ex.what());
            }
        }
    });
}

void settlementExec(ExecContext& c)
{
    LILA_ZONE();

    double planeY = 0.0;
    Site site = siteFrom(*c.geometry("site"), &planeY);
    site.size = std::max(100.0, c.f("size"));
    const uint64_t key = execKey(c, site, planeY);
    // Parts neither shown nor wired on are not made: a city's lots, footprints and ground are millions of points.
    auto wired = [&](const char* socket) {
        return std::ranges::any_of(c.group.links, [&](const gn::GLink& k) { return k.fromNode == c.node.name && k.fromSocket == socket; });
    };
    OutputOptions out;
    out.ground = c.b("showGround") || wired("ground");
    out.lots = c.b("showLots") || wired("lots");
    out.envelopes = c.b("showBuildings") || wired("buildings");
    const uint64_t fileKey = mixKey(mixKey(key, uint64_t(out.ground) | uint64_t(out.lots) << 1 | uint64_t(out.envelopes) << 2), buildId());
    auto send = [&](const Parts& parts, const GeometryPtr& joined) {
        c.out("streets", parts.streets);
        c.out("lots", parts.lots);
        c.out("buildings", parts.buildings);
        c.out("water", parts.water);
        c.out("levels", parts.levels);
        c.out("ground", parts.ground);
        c.out("geometry", joined);
    };
    {
        ExecCache& cache = execCache();
        std::lock_guard lock(cache.lock);
        if (const auto it = cache.entries.find(c.env.owner); it != cache.entries.end() && it->second.key == key)
        {
            send(it->second.parts, it->second.joined);
            return;
        }
    }
    // The parts the settlement shows, as one geometry.
    auto joinShown = [&](const Parts& parts) {
        std::vector<GeometryPtr> shown;
        if (c.b("showStreets"))
        {
            shown.push_back(parts.streets);
            shown.push_back(parts.water);
            shown.push_back(parts.levels);
        }
        if (c.b("showGround"))
            shown.push_back(parts.ground);
        if (c.b("showLots"))
            shown.push_back(parts.lots);
        if (c.b("showBuildings"))
            shown.push_back(parts.buildings);
        return gn::makeGeometry(gn::join(shown));
    };
    if (std::optional<ExecCache::Entry> saved = readDiskCache(fileKey))
    {
        saved->key = key;
        saved->joined = joinShown(saved->parts);
        send(saved->parts, saved->joined);
        ExecCache& cache = execCache();
        std::lock_guard lock(cache.lock);
        cache.entries[c.env.owner] = std::move(*saved);
        return;
    }
    Options o;
    try
    {
        o = optionsFrom([&](const char* id) { return c.f(id); }, [&](const char* id) { return c.i(id); },
                        [&](const char* id) { return c.s(id); }, [&](const char* id) { return c.b(id); });
        applyEdits(site, parseEdits(c.s("edits")));
    }
    catch (const std::exception& e)
    {
        throw gn::ExecError(std::string("Settlement: ") + e.what());
    }
    const Ground ground = groundFrom(*c.geometry("ground"), planeY);
    const WalkSurface walk = walkFrom(*c.geometry("walkable"), o.walk);
    Layout l;
    try
    {
        l = buildPlanned(site, ground, o, &walk);
    }
    catch (const std::runtime_error& e)
    {
        throw gn::ExecError(std::string("Settlement: ") + e.what());
    }
    const Parts parts = toGeometry(l, ground, out);
    c.out("streets", parts.streets);
    c.out("lots", parts.lots);
    c.out("buildings", parts.buildings);
    c.out("water", parts.water);
    c.out("levels", parts.levels);
    c.out("ground", parts.ground);
    const GeometryPtr joined = joinShown(parts);
    c.out("geometry", joined);
    ExecCache& cache = execCache();
    std::lock_guard lock(cache.lock);
    cache.entries[c.env.owner] = {key, fileKey, parts, joined};
    // Nodes deleted since leave entries behind: the oldest ids go first.
    while (cache.entries.size() > 16)
        cache.entries.erase(cache.entries.begin());
}

gn::NodeDecl settlementDecl()
{
    const Options o;
    std::string profiles;
    for (const std::string& n : profileNames())
        profiles += (profiles.empty() ? "" : ", ") + n;
    return {
        .type = "Settlement",
        .label = "Settlement",
        .category = "Settlement",
        .doc = "Lays out a settlement inside an outline. Arterial roads run over the ground from the centre to gates and "
               "attractors, and streets are grown, gridded or ringed by the profile's pattern. Blocks fill the space between "
               "streets. Lots line the streets, and each lot has a building envelope (the space a building may fill, with its "
               "footprint, floors, height and roof). Exclusions (closed loops with int edge attribute exclude, or in edits) "
               "are left empty. Edits add streets and routes, which go over the ground or across the walkable mesh. "
               "Streets are carriageway and sidewalk strips with face attributes street, class (0 arterial, 1 collector, 2 local, "
               "3 alley, 4 path), path (the edit id, -1 when generated) and material (asphalt, sidewalk, earth, paving or concrete "
               "slots). Ground is each block's yards, park or square and the lots that show their own ground (vacant lots, works "
               "yards, fields, graveyards). It has face attributes block and material. Lots are "
               "outlines with an edge attribute lot. Envelopes are closed volumes with face attributes lot, use (0 residential, "
               "1 commercial, 2 civic), floors and part (0 wall, 1 roof, 2 floor). Curves has the centrelines, lot outlines "
               "and footprints. Lengths are cm, Y up.",
        .sockets = {.inputs = {geoSocket("site", "Outline (the largest closed curve or loose-edge loop), fixed streets (open lines) "
                                                 "and points (the first is the centre, the rest attractors main roads run to). Loose "
                                                 "edges with int attribute road are main roads arriving from outside. With int "
                                                 "attribute water they are rivers, and float attribute width is their width. Loops with "
                                                 "int attribute exclude are exclusions."),
                               geoSocket("ground", "Mesh the settlement stands on. Empty for flat ground at the site's height."),
                               in("profile", Socket::String, "medievalTown", "Style: " + profiles + "."),
                               in("pattern", Socket::String, "", "Override the profile's pattern: organic, grid, radial, linear, organicGrid, "
                                                              "none, tensor, contour, osm, example."),
                               in("overrides", Socket::String, "", "JSON object of profile fields to change, such as {\"maxFloors\": 6}."),
                               in("size", Socket::Float, 40000.0, "Side of the square used when the site has no outline.", 100.0),
                               in("growth", Socket::Float, o.growth, "0 to 1: how far the settlement has grown.", 0.0, 1.0),
                               in("heightScale", Socket::Float, o.heightScale, "Multiplies every building's floors.", 0.0),
                               in("widthScale", Socket::Float, o.widthScale, "Multiplies every street width.", 0.05),
                               in("lotScale", Socket::Float, o.lotScale, "Multiplies lot frontage, depth and building depth.", 0.05),
                               in("seed", Socket::Int, int64_t(o.seed), "Another seed gives another settlement on the same site."),
                               in("blocks", Socket::Bool, true, "Blocks and lots between the streets. Off for streets and paths only."),
                               in("buildings", Socket::Bool, true, "A building envelope on each lot. Off for empty lots."),
                               in("edits", Socket::String, "", "Streets, routes, exclusions and road profiles as JSON (settlementAddStreet, "
                                                          "settlementRoute and settlementAddExclusion write it)."),
                               geoSocket("walkable", "Mesh routes may walk on: a structure's ramps, terraces and floors."),
                               in("walkSlope", Socket::Float, o.walk.maxSlope, "Steepest walkable face, degrees.", 0.0, 89.0),
                               in("walkStep", Socket::Float, o.walk.step, "Height a walk may step between separate pieces, cm.", 0.0),
                               in("showStreets", Socket::Bool, true, "Include streets in geometry."),
                               in("showLots", Socket::Bool, true, "Include lot outlines in geometry."),
                               in("showBuildings", Socket::Bool, true, "Include building envelopes in geometry."),
                               in("showGround", Socket::Bool, true, "Include the ground of blocks and lots in geometry."),
                               in("generators", Socket::String, "", "Tensor fields, eras, districts, walls, imported streets and levels as "
                                                               "JSON (settlementCreate's generator flags write it).")},
                    .outputs = {geoSocket("geometry", "What the show inputs select, joined."),
                                geoSocket("streets", "Street ribbons and centreline curves."),
                                geoSocket("lots", "Lot outlines as loose edges and closed curves."),
                                geoSocket("buildings", "Building envelopes as closed meshes, footprints as closed curves."),
                                geoSocket("water", "River ribbons."),
                                geoSocket("ground", "Ground of blocks and lots: yards, parks, squares, vacant lots, works yards."),
                                geoSocket("levels", "Levels above the ground as curves. They are deck streets and outlines, elevated roads, ramps, "
                                                    "skybridges and air lanes. Their attributes are class, layer and kind (0 deck, 1 elevated, 2 ramp, "
                                                    "3 skybridge, 4 air, 5 deck outline).")}},
        .exec = settlementExec,
    };
}

void setCurveInts(gn::CurveSet& cs, const std::vector<std::pair<const char*, std::vector<int32_t>>>& layers)
{
    cs.syncSizes();
    for (const auto& [name, values] : layers)
        cs.curveAttrs.add(name, geo::AttrType::Int);
    for (const auto& [name, values] : layers)
    {
        std::span<int32_t> out = cs.curveAttrs.get<int32_t>(name);
        std::copy(values.begin(), values.begin() + std::min(values.size(), out.size()), out.begin());
    }
}

std::vector<glm::dvec3> draped(const Polygon& p, const Ground& g, double lift)
{
    std::vector<glm::dvec3> out;
    for (const Vec2& q : p.pts)
        out.push_back({q.x, g.height(q) + lift, q.y});
    return out;
}
} // namespace

Site siteFrom(const gn::Geometry& g, double* planeY)
{
    Site site;
    std::vector<Chain> all;
    double ySum = 0.0;
    size_t yCount = 0;
    if (g.curves)
    {
        const gn::CurveSet ev = g.curves->evaluated();
        for (size_t k = 0; k < ev.numCurves(); ++k)
        {
            const auto pts = ev.curvePoints(k);
            all.push_back({std::vector<glm::dvec3>(pts.begin(), pts.end()), ev.cyclic[k] != 0});
        }
    }
    const geo::Mesh* meshes[] = {g.mesh.get(), g.points.get()};
    for (const geo::Mesh* m : meshes)
    {
        if (!m)
            continue;
        for (Chain& c : chains(*m))
            all.push_back(std::move(c));
        for (geo::Index p = 0; p < m->pointCapacity(); ++p)
            if (m->pointValid(p) && m->pointEdge(p) == geo::kInvalid)
            {
                site.attractors.push_back({m->position(p).x, m->position(p).z});
                ySum += m->position(p).y;
                ++yCount;
            }
    }
    site.hasCenter = !site.attractors.empty();
    double bestArea = 0.0;
    int outline = -1;
    for (size_t k = 0; k < all.size(); ++k)
    {
        for (const glm::dvec3& p : all[k].pts)
        {
            ySum += p.y;
            ++yCount;
        }
        if (all[k].kind == 0 && all[k].closed && all[k].pts.size() >= 3)
        {
            const double a = std::abs(signedArea(flatPoints(all[k].pts)));
            if (a > bestArea)
            {
                bestArea = a;
                outline = int(k);
            }
        }
    }
    for (size_t k = 0; k < all.size(); ++k)
    {
        if (int(k) == outline)
            site.outline = flatPoints(all[k].pts);
        else if (all[k].kind == 3)
        {
            Exclusion x;
            x.pts = flatPoints(all[k].pts);
            if (x.pts.size() >= 3)
                site.exclusions.push_back(std::move(x));
        }
        else if (all[k].kind == 2)
            site.water.push_back({flatPoints(all[k].pts), all[k].width > 0.0 ? all[k].width : 2000.0});
        else if (all[k].kind == 1)
            site.roads.push_back(flatPoints(all[k].pts));
        else
        {
            std::vector<Vec2> s = flatPoints(all[k].pts);
            if (all[k].closed)
                s.push_back(s.front());
            site.streets.push_back(std::move(s));
        }
    }
    if (planeY)
        *planeY = yCount ? ySum / double(yCount) : 0.0;
    return site;
}

Ground groundFrom(const gn::Geometry& g, double planeY)
{
    if (g.mesh && g.mesh->numFaces() > 0)
        return Ground::fromMesh(*g.mesh, 200.0);
    return Ground::plane(planeY);
}

WalkSurface walkFrom(const gn::Geometry& g, const WalkOptions& o)
{
    if (g.mesh && g.mesh->numFaces() > 0)
        return WalkSurface::fromMesh(*g.mesh, o);
    return {};
}

json parseEdits(const std::string& text)
{
    if (text.empty())
        return json::object();
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object())
        throw std::runtime_error("edits isn't a JSON object");
    return j;
}

Options optionsFrom(const std::function<double(const char*)>& f, const std::function<int64_t(const char*)>& i,
                    const std::function<std::string(const char*)>& s, const std::function<bool(const char*)>& b)
{
    Options o;
    const std::string profile = s("profile");
    if (!builtinProfile(profile, &o.profile))
    {
        std::string names;
        for (const std::string& n : profileNames())
            names += (names.empty() ? "" : ", ") + n;
        throw std::runtime_error("unknown profile '" + profile + "' (" + names + ")");
    }
    const std::string pattern = s("pattern");
    if (!pattern.empty() && !parsePattern(pattern, &o.profile.pattern))
        throw std::runtime_error("unknown pattern '" + pattern + "' (organic, grid, radial, linear, organicGrid, none, tensor, contour, osm, example)");
    const std::string overrides = s("overrides");
    if (!overrides.empty())
    {
        json j = json::parse(overrides, nullptr, false);
        if (j.is_discarded())
            throw std::runtime_error("overrides isn't valid JSON");
        applyJson(o.profile, j);
    }
    o.seed = uint32_t(i("seed"));
    o.growth = std::clamp(f("growth"), 0.0, 1.0);
    o.heightScale = std::max(0.0, f("heightScale"));
    o.widthScale = std::max(0.05, f("widthScale"));
    o.lotScale = std::max(0.05, f("lotScale"));
    o.blocks = b("blocks");
    o.buildings = b("buildings");
    o.walk.maxSlope = std::clamp(f("walkSlope"), 0.0, 89.0);
    o.walk.step = std::max(0.0, f("walkStep"));
    if (const std::string gen = s("generators"); !gen.empty())
    {
        o.generators = json::parse(gen, nullptr, false);
        if (o.generators.is_discarded() || !o.generators.is_object())
            throw std::runtime_error("generators isn't a JSON object");
        parseGenerators(o.generators);
    }
    return o;
}

Parts toGeometry(const Layout& l, const Ground& ground, const OutputOptions& o)
{
    LILA_ZONE();

    MeshParts meshes = toMeshes(l, ground, o);
    for (const std::string& w : meshes.warnings)
        lila::log::warn("Settlement: {}", w);

    gn::CurveSet centre;
    std::vector<int32_t> lineClass, linePath, lineSurface;
    for (const StreetLine& line : streetLines(l, ground))
    {
        centre.addCurve(line.pts, false);
        lineClass.push_back(int32_t(line.cls));
        linePath.push_back(int32_t(line.path));
        lineSurface.push_back(line.surface ? 1 : 0);
    }
    setCurveInts(centre, {{"class", lineClass}, {"path", linePath}, {"surface", lineSurface}});

    gn::CurveSet lotCurves;
    std::vector<int32_t> lotId, lotUse;
    for (const Lot& lot : o.lots ? std::span<const Lot>(l.lots) : std::span<const Lot>())
    {
        lotCurves.addCurve(draped(lot.outline, ground, 3.0), true);
        lotId.push_back(lot.id);
        lotUse.push_back(int32_t(lot.use));
    }
    setCurveInts(lotCurves, {{"lot", lotId}, {"use", lotUse}});

    gn::CurveSet footprints;
    std::vector<int32_t> fpLot, fpUse, fpFloors;
    for (const Envelope& env : o.envelopes ? std::span<const Envelope>(l.envelopes) : std::span<const Envelope>())
    {
        std::vector<glm::dvec3> pts;
        for (const Vec2& q : env.footprint.pts)
            pts.push_back({q.x, env.ground, q.y});
        footprints.addCurve(pts, true);
        fpLot.push_back(env.lot);
        fpUse.push_back(int32_t(env.use));
        fpFloors.push_back(env.floors);
    }
    setCurveInts(footprints, {{"lot", fpLot}, {"use", fpUse}, {"floors", fpFloors}});

    gn::CurveSet levels;
    std::vector<int32_t> levelClass, levelLayer, levelKind;
    for (const LevelLine& line : levelLines(l, ground))
    {
        levels.addCurve(line.pts, false);
        levelClass.push_back(int32_t(line.cls));
        levelLayer.push_back(line.layer);
        const char* kinds[] = {"deck", "elevated", "ramp", "skybridge", "air"};
        levelKind.push_back(int32_t(std::ranges::find(kinds, line.kind) - std::begin(kinds)));
    }
    if (l.gen)
        for (size_t k = 0; k < l.gen->levels.size(); ++k)
            if (const Level& lv = l.gen->levels[k]; lv.kind == "deck" && lv.outline.pts.size() >= 3)
            {
                std::vector<glm::dvec3> ring;
                for (const Vec2& q : lv.outline.pts)
                    ring.push_back({q.x, lv.height, q.y});
                levels.addCurve(ring, true);
                levelClass.push_back(int32_t(StreetClass::Boundary));
                levelLayer.push_back(int32_t(k) + 1);
                levelKind.push_back(5);
            }
    setCurveInts(levels, {{"class", levelClass}, {"layer", levelLayer}, {"kind", levelKind}});

    auto pack = [](geo::Mesh m, gn::CurveSet cs) {
        Geometry g;
        if (m.numPoints() > 0)
            g.mesh = std::make_shared<const geo::Mesh>(std::move(m));
        if (cs.numCurves() > 0)
            g.curves = std::make_shared<const gn::CurveSet>(std::move(cs));
        return gn::makeGeometry(std::move(g));
    };
    return {pack(std::move(meshes.streets), std::move(centre)), pack(std::move(meshes.lots), std::move(lotCurves)),
            pack(std::move(meshes.envelopes), std::move(footprints)), pack(std::move(meshes.water), gn::CurveSet()),
            pack(geo::Mesh(), std::move(levels)), pack(std::move(meshes.ground), gn::CurveSet())};
}

bool registerNodes(ext::Context& ctx)
{
    lila::events::subscribe(lila::events::Event::SceneSaved, [](const lila::events::EventData& e) { writeDiskCache(e.path); }, "Settlement");
    return gn::registerDecl(ctx, settlementDecl()) != nullptr;
}

void joinDiskCacheWriter()
{
    std::lock_guard lock(gWriterMutex);
    if (gWriter.joinable())
        gWriter.join();
}
} // namespace settlement

LILA_EXTENSION_EXPORT void lilaExtensionUninit(lila::ext::Context&) { settlement::joinDiskCacheWriter(); }

LILA_EXTENSION_EXPORT int lilaExtensionInit(lila::ext::Context& ctx)
{
    if (!settlement::registerNodes(ctx))
        return 1;
    settlement::registerCommands(ctx);
    settlement::registerUi(ctx);
    return 0;
}
