#include "learn/Ghosts.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "geo/Mesh.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Node.h"
#include "scene/Transform.h"

#include <tbb/parallel_for.h>

#include <charconv>
#include <cmath>
#include <format>
#include <fstream>
#include <map>
#include <set>

namespace lila::learn::ghosts
{
namespace fs = std::filesystem;
using namespace lila::scene;

namespace
{
uint64_t fnv(uint64_t h, const void* data, size_t n)
{
    const auto* b = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; ++i)
    {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}

float rounded(double v)
{
    return float(std::round(v * 1000.0) / 1000.0);
}
} // namespace

std::string besideCheckpoint(const std::string& checkpoint)
{
    if (checkpoint.empty())
        return {};
    const fs::path p = paths::fromUtf8(checkpoint);
    if (p.parent_path().filename() == "checkpoints")
        return paths::toUtf8(p.parent_path().parent_path() / "ghosts" / (p.stem().string() + ".json"));
    return paths::toUtf8(p.parent_path() / (p.stem().string() + ".ghost.json"));
}

void write(const fs::path& file, size_t maxEdges)
{
    prepare(file, maxEdges)();
}

std::function<void()> prepare(const fs::path& file, size_t maxEdges)
{
    struct Source
    {
        std::string name;
        MeshPtr mesh;
        glm::dmat4 world;
    };
    std::vector<Source> sources;
    Graph& g = Graph::current();
    g.evaluate();
    for (NodeId id : g.nodes())
    {
        Node* n = g.node(id);
        if (!n || !n->type().isA("mesh"))
            continue;
        MeshPtr m;
        try
        {
            m = n->as<MeshPtr>(MeshNode::kOutMesh);
        }
        catch (const std::exception&)
        {
        }
        if (!m)
            continue;
        if (size_t(m->edgeCapacity()) > maxEdges)
        {
            log::info("Apprentice: {} has too many edges for a ghost, left out", n->name());
            continue;
        }
        sources.push_back({n->name(), std::move(m), n->as<glm::dmat4>(Transform::kWorldMatrix)});
    }
    // Written as text directly: dense meshes make millions of numbers, too many to build as json values first.
    return [file, sources = std::move(sources)] {
        std::vector<std::string> parts(sources.size());
        tbb::parallel_for(size_t(0), sources.size(), [&](size_t k) {
            std::string& text = parts[k];
            char buf[32];
            auto number = [&](auto v) {
                text.append(buf, std::to_chars(buf, buf + sizeof buf, v).ptr);
                text += ',';
            };
            const Source& src = sources[k];
            const geo::Mesh& m = *src.mesh;
            constexpr uint32_t kUnseen = ~0u;
            std::vector<uint32_t> remap(size_t(m.pointCapacity()), kUnseen);
            std::vector<float> points;
            std::vector<uint32_t> edges;
            uint32_t next = 0;
            uint64_t h = 1469598103934665603ull;
            auto point = [&](geo::Index p) {
                uint32_t& slot = remap[size_t(p)];
                if (slot == kUnseen)
                {
                    slot = next++;
                    const glm::dvec3 w = glm::dvec3(src.world * glm::dvec4(m.position(p), 1.0));
                    for (double c : {w.x, w.y, w.z})
                    {
                        float f = rounded(c);
                        if (!std::isfinite(f))
                            f = 0.0f; // JSON has no inf or nan
                        points.push_back(f);
                        h = fnv(h, &f, sizeof f);
                    }
                }
                return slot;
            };
            for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
            {
                if (!m.edgeValid(e))
                    continue;
                const uint32_t a = point(m.edgePoint(e, 0)), b = point(m.edgePoint(e, 1));
                edges.push_back(a);
                edges.push_back(b);
                h = fnv(h, &a, sizeof a);
                h = fnv(h, &b, sizeof b);
            }
            text += std::format(R"({{"name":{},"hash":"{:016x}","points":[)", json(src.name).dump(), h);
            text.reserve(text.size() + points.size() * 10 + edges.size() * 8);
            for (float f : points)
                number(f);
            if (!points.empty())
                text.pop_back();
            text += R"(],"edges":[)";
            for (uint32_t e : edges)
                number(e);
            if (!edges.empty())
                text.pop_back();
            text += "]}";
        });
        std::string text = R"({"format":1,"meshes":[)";
        for (size_t k = 0; k < parts.size(); ++k)
        {
            if (k)
                text += ',';
            text += parts[k];
        }
        text += "]}\n";
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        std::ofstream out(file, std::ios::binary);
        out << text;
    };
}

std::vector<Mesh> read(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in)
        throw std::runtime_error("no ghost at " + paths::toUtf8(file));
    const json doc = json::parse(in);
    std::vector<Mesh> out;
    for (const json& m : doc.value("meshes", json::array()))
    {
        Mesh g;
        g.name = m.value("name", std::string());
        g.hash = m.value("hash", std::string());
        const json& pts = m["points"];
        for (size_t i = 0; i + 2 < pts.size(); i += 3)
            g.points.emplace_back(pts[i].get<float>(), pts[i + 1].get<float>(), pts[i + 2].get<float>());
        for (const json& e : m["edges"])
            g.edges.push_back(e.get<uint32_t>());
        out.push_back(std::move(g));
    }
    return out;
}

const std::vector<Mesh>& forStep(const Lesson& lesson, const Step& step)
{
    static std::map<std::string, std::vector<Mesh>> cache;
    static const std::vector<Mesh> none;
    const fs::path endFile = lesson.resolve(besideCheckpoint(step.endCheckpoint));
    if (endFile.empty())
        return none;
    const std::string key = paths::toUtf8(endFile) + "|" + besideCheckpoint(step.startCheckpoint);
    if (auto it = cache.find(key); it != cache.end())
        return it->second;
    std::vector<Mesh> result;
    try
    {
        std::vector<Mesh> end = read(endFile);
        std::set<std::string> before;
        if (!step.startCheckpoint.empty())
        {
            try
            {
                for (const Mesh& m : read(lesson.resolve(besideCheckpoint(step.startCheckpoint))))
                    before.insert(m.name + "|" + m.hash);
            }
            catch (const std::exception&)
            {
            }
        }
        for (Mesh& m : end)
            if (!before.contains(m.name + "|" + m.hash))
                result.push_back(std::move(m));
    }
    catch (const std::exception&)
    {
    }
    return cache.emplace(key, std::move(result)).first->second;
}
} // namespace lila::learn::ghosts
