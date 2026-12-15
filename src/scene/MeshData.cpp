#include "scene/MeshData.h"

#include "core/PackedArray.h"
#include "core/Profile.h"
#include "core/UninitVector.h"
#include "geo/ColorSets.h"
#include "geo/Mesh.h"
#include "scene/HudStats.h"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_reduce.h>
#include <tbb/parallel_scan.h>

#include <atomic>
#include <functional>
#include <stdexcept>

namespace lila::scene
{
namespace
{
using geo::Index;

json layerData(const geo::Attribute& a, std::span<const Index> order)
{
    json data = json::array();
    int n = geo::attrTypeComponents(a.type());
    for (Index i : order)
    {
        const std::byte* p = a.raw(i);
        switch (a.type())
        {
        case geo::AttrType::Int:
        {
            int32_t v;
            std::memcpy(&v, p, 4);
            data.push_back(v);
            break;
        }
        case geo::AttrType::Bool: data.push_back(bool(*reinterpret_cast<const bool*>(p))); break;
        default:
            for (int k = 0; k < n; ++k)
            {
                float v;
                std::memcpy(&v, p + k * 4, 4);
                data.push_back(v);
            }
        }
    }
    return data;
}

/** A flat numeric array from a mesh document: plain json, or packed as a binary scene file loads it. */
struct Numbers
{
    const json& j;
    const uint8_t* data = nullptr;
    packed::DType dtype = packed::DType::F64;
    size_t n = 0;

    explicit Numbers(const json& v) : j(v)
    {
        if (packed::is(v))
        {
            data = v.get_binary().data();
            dtype = packed::dtype(v);
            n = packed::count(v);
        }
        else
            n = v.is_array() ? v.size() : 0;
    }
    size_t size() const { return n; }
    double number(size_t i) const
    {
        if (!data)
            return j[i].is_boolean() ? double(j[i].get<bool>()) : j[i].get<double>();
        switch (dtype)
        {
        case packed::DType::F64: { double v; std::memcpy(&v, data + i * 8, 8); return v; }
        case packed::DType::F32: { float v; std::memcpy(&v, data + i * 4, 4); return v; }
        case packed::DType::I32: { int32_t v; std::memcpy(&v, data + i * 4, 4); return v; }
        case packed::DType::U32: { uint32_t v; std::memcpy(&v, data + i * 4, 4); return v; }
        case packed::DType::Bool: return data[i];
        }
        return 0.0;
    }
    std::vector<Index> indices() const
    {
        std::vector<Index> out(n);
        if (data && (dtype == packed::DType::U32 || dtype == packed::DType::I32))
            std::memcpy(out.data(), data, n * sizeof(Index));
        else
            for (size_t i = 0; i < n; ++i)
                out[i] = Index(number(i));
        return out;
    }
};

/** The packed element type that holds an attribute's values byte for byte. */
packed::DType storageType(geo::AttrType t)
{
    return t == geo::AttrType::Int ? packed::DType::I32 : t == geo::AttrType::Bool ? packed::DType::Bool : packed::DType::F32;
}

/** Fills a layer from its saved values; entry k goes to element order[k], or to element k when identity is set. */
void setLayerData(geo::Attribute& a, const json& data, std::span<const Index> order, bool identity)
{
    const Numbers values(data);
    const int n = geo::attrTypeComponents(a.type());
    // Every entry, dropped or not, takes the same number of values, so each one's offset is known up front.
    const size_t stride = a.type() == geo::AttrType::Int || a.type() == geo::AttrType::Bool ? 1 : size_t(n);
    const size_t entries = identity ? a.size() : order.size();
    if (identity && values.data && values.dtype == storageType(a.type()) && values.size() == entries * stride)
    {
        const size_t bytes = entries * a.stride();
        constexpr size_t kBlock = size_t(4) << 20;
        tbb::parallel_for(size_t(0), (bytes + kBlock - 1) / kBlock, [&](size_t b) {
            std::memcpy(a.raw(0) + b * kBlock, values.data + b * kBlock, std::min(kBlock, bytes - b * kBlock));
        });
        return;
    }
    tbb::parallel_for(tbb::blocked_range<size_t>(0, entries, 16384), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t k = r.begin(); k != r.end(); ++k)
        {
            const Index i = identity ? Index(k) : order[k];
            if (i == geo::kInvalid)
                continue;
            const size_t at = k * stride;
            std::byte* p = a.raw(i);
            switch (a.type())
            {
            case geo::AttrType::Int:
            {
                int32_t v = at < values.size() ? int32_t(values.number(at)) : 0;
                std::memcpy(p, &v, 4);
                break;
            }
            case geo::AttrType::Bool: *reinterpret_cast<bool*>(p) = at < values.size() && values.number(at) != 0.0; break;
            default:
                for (int c = 0; c < n; ++c)
                {
                    float v = at + c < values.size() ? float(values.number(at + c)) : 0.0f;
                    std::memcpy(p + c * 4, &v, 4);
                }
            }
        }
    });
}

geo::AttrType typeFromName(const std::string& s)
{
    for (auto t : {geo::AttrType::Float, geo::AttrType::Float2, geo::AttrType::Float3, geo::AttrType::Float4, geo::AttrType::Int,
                   geo::AttrType::Bool})
        if (s == geo::attrTypeName(t))
            return t;
    throw std::invalid_argument("unknown attribute type '" + s + "'");
}
} // namespace

namespace
{
/** Bounds and counts, read without the arrays: paging culls and sizes a mesh still on disk by them. */
void addSummary(const geo::Mesh& mesh, json& out)
{
    if (const geo::Bounds b = mesh.bounds(); b.valid())
        out["bounds"] = {b.min.x, b.min.y, b.min.z, b.max.x, b.max.y, b.max.z};
    size_t tris = 0;
    for (geo::Index f = 0; f < mesh.faceCapacity(); ++f)
        if (mesh.faceValid(f))
            tris += size_t(std::max<geo::Index>(mesh.faceSize(f), 2) - 2);
    out["counts"] = {size_t(mesh.numFaces()), size_t(mesh.numPoints()), size_t(mesh.numEdges()), tris};
    // UVs per set, as the HUD counts them (corners at a point sharing a UV count once).
    json uvs = json::object();
    for (size_t i = 0; i < mesh.cornerAttrs().layerCount(); ++i)
        if (const geo::Attribute& a = mesh.cornerAttrs().layer(i); a.type() == geo::AttrType::Float2)
            uvs[a.name()] = hud::countUvs(mesh, a.name());
    if (!uvs.empty())
        out["uvCounts"] = std::move(uvs);
}
} // namespace

json meshToJson(const geo::Mesh& mesh)
{
    LILA_ZONE();

    json points = json::array();
    std::vector<Index> pointOrder, pointRemap(mesh.pointCapacity(), geo::kInvalid);
    for (Index p = 0; p < mesh.pointCapacity(); ++p)
        if (mesh.pointValid(p))
        {
            pointRemap[p] = Index(pointOrder.size());
            pointOrder.push_back(p);
            const glm::dvec3& v = mesh.position(p);
            points.push_back({v.x, v.y, v.z});
        }

    json sizes = json::array(), indices = json::array();
    std::vector<Index> faceOrder, cornerOrder;
    for (Index f = 0; f < mesh.faceCapacity(); ++f)
    {
        if (!mesh.faceValid(f))
            continue;
        faceOrder.push_back(f);
        sizes.push_back(mesh.faceSize(f));
        mesh.forEachFaceCorner(f, [&](Index c) {
            cornerOrder.push_back(c);
            indices.push_back(pointRemap[mesh.cornerPoint(c)]);
        });
    }

    std::vector<Index> edgeOrder;
    json edges = json::array();
    for (Index e = 0; e < mesh.edgeCapacity(); ++e)
        if (mesh.edgeValid(e))
        {
            edgeOrder.push_back(e);
            edges.push_back(pointRemap[mesh.edgePoint(e, 0)]);
            edges.push_back(pointRemap[mesh.edgePoint(e, 1)]);
        }

    json layers = json::array();
    const std::pair<geo::Domain, const std::vector<Index>*> domains[] = {
        {geo::Domain::Point, &pointOrder}, {geo::Domain::Edge, &edgeOrder}, {geo::Domain::Face, &faceOrder}, {geo::Domain::Corner, &cornerOrder}};
    for (auto [domain, order] : domains)
    {
        const geo::AttributeSet& set = mesh.attributes(domain);
        for (size_t i = 0; i < set.layerCount(); ++i)
        {
            const geo::Attribute& a = set.layer(i);
            layers.push_back({{"name", a.name()}, {"domain", geo::domainName(domain)}, {"type", geo::attrTypeName(a.type())},
                              {"data", layerData(a, *order)}});
        }
    }

    json out = {{"points", std::move(points)}, {"faceSizes", std::move(sizes)}, {"faceIndices", std::move(indices)}};
    if (!edges.empty())
        out["edges"] = std::move(edges);
    if (!layers.empty())
        out["layers"] = std::move(layers);
    if (!mesh.materialNames().empty())
        out["materials"] = mesh.materialNames();
    if (const geo::ColorSetInfo& cs = mesh.colorSetInfo(); !cs.current.empty() || !cs.half.empty())
        out["colorSets"] = {{"current", cs.current}, {"half", cs.half}};
    addSummary(mesh, out);
    return out;
}

namespace
{
/** Runs fn(begin, end) over [0, n) in parallel blocks; small ranges stay on this thread. */
template <class F> void blocks(size_t n, F&& fn)
{
    constexpr size_t kGrain = 1 << 14;
    if (n <= kGrain)
        return n ? fn(size_t(0), n) : void();
    tbb::parallel_for(tbb::blocked_range<size_t>(0, n, kGrain), [&](const tbb::blocked_range<size_t>& r) { fn(r.begin(), r.end()); });
}

/**
 * Which elements are written, in order: ids[k] is the k-th, or element k itself while ids is empty (nothing of the
 * kind is deleted).
 */
struct Order
{
    size_t size = 0;
    UninitVector<Index> ids;

    Index operator[](size_t k) const { return ids.empty() ? Index(k) : ids[k]; }
};

/** The valid elements of a capacity in id order, found in parallel; identity when all are valid. */
template <class Valid> Order validOrder(Index capacity, size_t count, Valid&& valid)
{
    Order o;
    o.size = count;
    if (count == capacity)
        return o;
    constexpr size_t kBlock = 1 << 16;
    const size_t blockCount = (size_t(capacity) + kBlock - 1) / kBlock;
    std::vector<size_t> start(blockCount + 1, 0);
    tbb::parallel_for(size_t(0), blockCount, [&](size_t b) {
        size_t n = 0;
        for (Index i = Index(b * kBlock); i < std::min<size_t>(capacity, (b + 1) * kBlock); ++i)
            n += valid(i) ? 1 : 0;
        start[b + 1] = n;
    });
    for (size_t b = 0; b < blockCount; ++b)
        start[b + 1] += start[b];
    o.ids.resize(start[blockCount]);
    o.size = o.ids.size();
    tbb::parallel_for(size_t(0), blockCount, [&](size_t b) {
        size_t at = start[b];
        for (Index i = Index(b * kBlock); i < std::min<size_t>(capacity, (b + 1) * kBlock); ++i)
            if (valid(i))
                o.ids[at++] = i;
    });
    return o;
}

/** Layer values in the order given, packed as-is: Int and float components are 4 bytes each, Bool one. */
json packedLayer(const geo::Attribute& a, const Order& order)
{
    const size_t stride = a.type() == geo::AttrType::Bool ? 1 : size_t(geo::attrTypeComponents(a.type())) * 4;
    auto fill = [&](unsigned char* out) {
        if (order.size == 0)
            return;
        if (order.ids.empty() && a.stride() == stride)
        {
            const auto* src = reinterpret_cast<const unsigned char*>(a.raw(0));
            blocks(order.size, [&](size_t b, size_t e) { std::memcpy(out + b * stride, src + b * stride, (e - b) * stride); });
            return;
        }
        blocks(order.size, [&](size_t b, size_t e) {
            for (size_t k = b; k < e; ++k)
                std::memcpy(out + k * stride, a.raw(order[k]), stride);
        });
    };
    if (a.type() == geo::AttrType::Bool)
    {
        bool* out;
        json data = packed::alloc(order.size, out);
        fill(reinterpret_cast<unsigned char*>(out));
        return data;
    }
    const size_t n = stride / 4;
    if (a.type() == geo::AttrType::Int)
    {
        int32_t* out;
        json data = packed::alloc(order.size * n, out);
        fill(reinterpret_cast<unsigned char*>(out));
        return data;
    }
    float* out;
    json data = packed::alloc(order.size * n, out);
    fill(reinterpret_cast<unsigned char*>(out));
    return data;
}
} // namespace

json meshToJsonPacked(const geo::Mesh& mesh)
{
    LILA_ZONE();

    const Order pointOrder = validOrder(mesh.pointCapacity(), mesh.numPoints(), [&](Index p) { return mesh.pointValid(p); });
    const Order faceOrder = validOrder(mesh.faceCapacity(), mesh.numFaces(), [&](Index f) { return mesh.faceValid(f); });
    const Order edgeOrder = validOrder(mesh.edgeCapacity(), mesh.numEdges(), [&](Index e) { return mesh.edgeValid(e); });
    UninitVector<Index> pointRemap;
    if (!pointOrder.ids.empty())
    {
        pointRemap.resize(mesh.pointCapacity());
        tbb::parallel_for(size_t(0), pointOrder.size, [&](size_t k) { pointRemap[pointOrder.ids[k]] = Index(k); });
    }
    auto remap = [&](Index p) { return pointRemap.empty() ? p : pointRemap[p]; };

    // Face sizes first; their running sum says where each face's corners go, so the corners fill in parallel.
    Index* sizes;
    json sizesJson = packed::alloc(faceOrder.size, sizes);
    UninitVector<Index> cornerStart(faceOrder.size);
    blocks(faceOrder.size, [&](size_t b, size_t e) {
        for (size_t k = b; k < e; ++k)
            sizes[k] = mesh.faceSize(faceOrder[k]);
    });
    const size_t corners = tbb::parallel_scan(
        tbb::blocked_range<size_t>(0, faceOrder.size), size_t(0),
        [&](const tbb::blocked_range<size_t>& r, size_t sum, bool final) {
            for (size_t k = r.begin(); k < r.end(); ++k)
            {
                if (final)
                    cornerStart[k] = Index(sum);
                sum += sizes[k];
            }
            return sum;
        },
        std::plus<size_t>());
    Order cornerOrder;
    cornerOrder.size = corners;
    cornerOrder.ids.resize(corners);
    Index* indices;
    json faceIndices = packed::alloc(corners, indices);
    double* points;
    json pointsJson = packed::alloc(pointOrder.size * 3, points, 3);
    Index* edges;
    json edgesJson = packed::alloc(edgeOrder.size * 2, edges);
    if (pointOrder.ids.empty())
    {
        const auto* src = reinterpret_cast<const unsigned char*>(mesh.positions().data());
        blocks(pointOrder.size, [&](size_t b, size_t e) {
            std::memcpy(points + b * 3, src + b * sizeof(glm::dvec3), (e - b) * sizeof(glm::dvec3));
        });
    }
    else
        blocks(pointOrder.size, [&](size_t b, size_t e) {
            for (size_t k = b; k < e; ++k)
                std::memcpy(points + k * 3, &mesh.position(pointOrder.ids[k]), sizeof(glm::dvec3));
        });
    std::atomic<bool> cornersInOrder = true;
    blocks(faceOrder.size, [&](size_t b, size_t e) {
        bool inOrder = true;
        for (size_t k = b; k < e; ++k)
        {
            Index at = cornerStart[k];
            const Index end = at + sizes[k];
            mesh.forEachFaceCorner(faceOrder[k], [&](Index c) {
                if (at == end)
                    return;
                inOrder = inOrder && c == at;
                cornerOrder.ids[at] = c;
                indices[at++] = remap(mesh.cornerPoint(c));
            });
        }
        if (!inOrder)
            cornersInOrder = false;
    });
    // Corners laid out face after face, as a mesh built in one go has them, copy straight across.
    if (cornersInOrder && corners == mesh.cornerCapacity())
        cornerOrder.ids = {};
    blocks(edgeOrder.size, [&](size_t b, size_t e) {
        for (size_t k = b; k < e; ++k)
        {
            edges[k * 2] = remap(mesh.edgePoint(edgeOrder[k], 0));
            edges[k * 2 + 1] = remap(mesh.edgePoint(edgeOrder[k], 1));
        }
    });

    std::vector<std::pair<const geo::Attribute*, geo::Domain>> layerList;
    std::vector<const Order*> layerOrder;
    const std::pair<geo::Domain, const Order*> domains[] = {
        {geo::Domain::Point, &pointOrder}, {geo::Domain::Edge, &edgeOrder}, {geo::Domain::Face, &faceOrder}, {geo::Domain::Corner, &cornerOrder}};
    for (auto [domain, order] : domains)
    {
        const geo::AttributeSet& set = mesh.attributes(domain);
        for (size_t i = 0; i < set.layerCount(); ++i)
        {
            layerList.push_back({&set.layer(i), domain});
            layerOrder.push_back(order);
        }
    }
    std::vector<json> layerValues(layerList.size());
    tbb::parallel_for(size_t(0), layerList.size(), [&](size_t i) { layerValues[i] = packedLayer(*layerList[i].first, *layerOrder[i]); });
    json layers = json::array();
    for (size_t i = 0; i < layerList.size(); ++i)
    {
        const geo::Attribute& a = *layerList[i].first;
        layers.push_back({{"name", a.name()}, {"domain", geo::domainName(layerList[i].second)}, {"type", geo::attrTypeName(a.type())},
                          {"data", std::move(layerValues[i])}});
    }

    json out = {{"points", std::move(pointsJson)}, {"faceSizes", std::move(sizesJson)}, {"faceIndices", std::move(faceIndices)}};
    if (edgeOrder.size)
        out["edges"] = std::move(edgesJson);
    if (!layers.empty())
        out["layers"] = std::move(layers);
    if (!mesh.materialNames().empty())
        out["materials"] = mesh.materialNames();
    if (const geo::ColorSetInfo& cs = mesh.colorSetInfo(); !cs.current.empty() || !cs.half.empty())
        out["colorSets"] = {{"current", cs.current}, {"half", cs.half}};
    addSummary(mesh, out);
    return out;
}

MeshPtr meshFromJson(const json& j)
{
    LILA_ZONE();

    static const json kNone = json::array();
    auto member = [&](const char* key) -> const json& {
        auto it = j.find(key);
        return it == j.end() ? kNone : *it;
    };
    std::vector<glm::dvec3> points;
    if (const json& pj = member("points"); packed::is(pj))
    {
        const Numbers flat(pj);
        points.resize(flat.size() / 3);
        tbb::parallel_for(size_t(0), points.size(), [&](size_t i) {
            points[i] = {flat.number(i * 3), flat.number(i * 3 + 1), flat.number(i * 3 + 2)};
        });
    }
    else
        for (const json& p : pj)
            points.emplace_back(p[0].get<double>(), p[1].get<double>(), p[2].get<double>());
    std::vector<Index> sizes = Numbers(member("faceSizes")).indices();
    std::vector<Index> indices = Numbers(member("faceIndices")).indices();
    auto mesh = std::make_shared<geo::Mesh>(geo::Mesh::fromPolygons(points, sizes, indices));

    // Entries saved in element order need no order vector.
    const std::vector<Index> pointOrder;

    // Faces that fromPolygons rejected leave holes in the order; match by walking the input.
    std::vector<Index> faceOrder, cornerOrder;
    if (mesh->faceCapacity() != sizes.size() || mesh->cornerCapacity() != indices.size())
    {
        Index f = 0, at = 0;
        for (Index s : sizes)
        {
            std::span<const Index> pts(indices.data() + at, s);
            at += s;
            Index found = geo::kInvalid;
            if (f < mesh->faceCapacity() && mesh->faceValid(f) && mesh->faceSize(f) == s && mesh->cornerPoint(mesh->faceCorner(f)) == pts[0])
                found = f++;
            faceOrder.push_back(found);
            if (found == geo::kInvalid)
                cornerOrder.insert(cornerOrder.end(), s, geo::kInvalid);
            else
                mesh->forEachFaceCorner(found, [&](Index c) { cornerOrder.push_back(c); });
        }
    }

    const std::vector<Index> edges = Numbers(member("edges")).indices();
    // A mesh saved by Lila rebuilds with the same edge ids, which saves a lookup per edge.
    std::vector<Index> edgeOrder;
    const bool sameEdges = edges.size() == size_t(mesh->edgeCapacity()) * 2 &&
                           tbb::parallel_reduce(
                               tbb::blocked_range<Index>(0, mesh->edgeCapacity(), 1 << 16), true,
                               [&](const tbb::blocked_range<Index>& r, bool ok) {
                                   for (Index e = r.begin(); ok && e < r.end(); ++e)
                                       ok = mesh->edgePoint(e, 0) == edges[e * 2] && mesh->edgePoint(e, 1) == edges[e * 2 + 1];
                                   return ok;
                               },
                               std::logical_and<bool>());
    if (!sameEdges)
    {
        edgeOrder.resize(edges.size() / 2);
        tbb::parallel_for(size_t(0), edgeOrder.size(), [&](size_t i) { edgeOrder[i] = mesh->findEdge(edges[i * 2], edges[i * 2 + 1]); });
        // Loose edges belong to no face, so fromPolygons doesn't rebuild them.
        for (size_t i = 0; i < edgeOrder.size(); ++i)
            if (const Index a = edges[i * 2], b = edges[i * 2 + 1]; edgeOrder[i] == geo::kInvalid && a != b && a < mesh->pointCapacity() && b < mesh->pointCapacity())
                edgeOrder[i] = mesh->addEdge(a, b);
    }

    for (const json& layer : member("layers"))
    {
        std::string domainName = layer.value("domain", "");
        geo::Domain domain = geo::Domain::Point;
        const std::vector<Index>* order = &pointOrder;
        if (domainName == "edge")
            domain = geo::Domain::Edge, order = &edgeOrder;
        else if (domainName == "face")
            domain = geo::Domain::Face, order = &faceOrder;
        else if (domainName == "corner")
            domain = geo::Domain::Corner, order = &cornerOrder;
        const std::string name = layer.value("name", "");
        const geo::AttrType type = typeFromName(layer.value("type", ""));
        const Numbers values(layer["data"]);
        const bool identity = domain == geo::Domain::Point || (domain == geo::Domain::Edge ? sameEdges : faceOrder.empty());
        // A layer whose saved values cover every element in order is filled whole, so it skips zeroing first.
        const bool whole = identity && values.data && values.dtype == storageType(type) &&
                           values.size() == mesh->attributes(domain).size() * size_t(geo::attrTypeComponents(type));
        geo::Attribute& a = whole ? mesh->attributes(domain).addUnset(name, type) : mesh->attributes(domain).add(name, type);
        setLayerData(a, layer["data"], *order, identity);
    }
    if (j.contains("materials"))
        mesh->materialNames() = j["materials"].get<std::vector<std::string>>();
    if (auto cs = j.find("colorSets"); cs != j.end() && cs->is_object())
    {
        mesh->colorSetInfo().current = cs->value("current", "");
        mesh->colorSetInfo().half = cs->value("half", std::vector<std::string>{});
    }
    geo::colors::adopt(*mesh);
    return mesh;
}
} // namespace lila::scene
