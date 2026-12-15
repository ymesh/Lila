#include "nedo/Network.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"

#include <Eigen/Dense>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <mutex>

namespace lila::nedo
{
namespace
{
constexpr char kMagic[4] = {'L', 'N', 'D', 'O'};
constexpr uint32_t kVersion = 1;
constexpr float kNormEps = 1e-5f;

template <class T> bool readValue(std::istream& in, T& v) { return bool(in.read(reinterpret_cast<char*>(&v), sizeof v)); }
template <class T> void writeValue(std::ostream& out, const T& v) { out.write(reinterpret_cast<const char*>(&v), sizeof v); }

bool readFloats(std::istream& in, std::vector<float>& v, size_t count)
{
    v.resize(count);
    return bool(in.read(reinterpret_cast<char*>(v.data()), std::streamsize(count * sizeof(float))));
}

bool readLinear(std::istream& in, Linear& l, int out, int inputs)
{
    l.out = out;
    l.in = inputs;
    return readFloats(in, l.weight, size_t(out) * size_t(inputs)) && readFloats(in, l.bias, size_t(out));
}

bool readNorm(std::istream& in, Norm& n, int width)
{
    n.width = width;
    return readFloats(in, n.gamma, size_t(width)) && readFloats(in, n.beta, size_t(width));
}

void appendLinear(std::vector<float>& out, const Linear& l)
{
    out.insert(out.end(), l.weight.begin(), l.weight.end());
    out.insert(out.end(), l.bias.begin(), l.bias.end());
}

void appendNorm(std::vector<float>& out, const Norm& n)
{
    out.insert(out.end(), n.gamma.begin(), n.gamma.end());
    out.insert(out.end(), n.beta.begin(), n.beta.end());
}

float softClip(float v) { return 10.f * std::tanh(v / 10.f); }
float silu(float v) { return v / (1.f + std::exp(-v)); }
float gelu(float v) { return 0.5f * v * (1.f + std::erf(v * 0.70710678118654752f)); }

using RowMat = Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>;
using ColMat = Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic>;

/** Y = W X + b for a block of vertices: X is in x count, one column per vertex (each vertex's values contiguous). */
void denseBlock(const Linear& l, const float* x, int count, float* y)
{
    const Eigen::Map<const RowMat> W(l.weight.data(), l.out, l.in);
    const Eigen::Map<const Eigen::VectorXf> b(l.bias.data(), l.out);
    const Eigen::Map<const ColMat> X(x, l.in, count);
    Eigen::Map<ColMat> Y(y, l.out, count);
    Y.noalias() = W * X;
    Y.colwise() += b;
}

/** y = W x + b over one vertex. */
void dense(const Linear& l, const float* x, float* y)
{
    for (int o = 0; o < l.out; ++o)
    {
        const float* w = l.weight.data() + size_t(o) * size_t(l.in);
        float acc = 0.f;
        for (int i = 0; i < l.in; ++i)
            acc += w[i] * x[i];
        y[o] = acc + l.bias[size_t(o)];
    }
}

void layerNorm(const Norm& n, const float* x, float* y)
{
    float mean = 0.f;
    for (int i = 0; i < n.width; ++i)
        mean += x[i];
    mean /= float(n.width);
    float var = 0.f;
    for (int i = 0; i < n.width; ++i)
        var += (x[i] - mean) * (x[i] - mean);
    var /= float(n.width);
    const float inv = 1.f / std::sqrt(var + kNormEps);
    for (int i = 0; i < n.width; ++i)
        y[i] = (x[i] - mean) * inv * n.gamma[size_t(i)] + n.beta[size_t(i)];
}

/** Pairwise fold of one block in place: the same tree a GPU workgroup reduction walks. */
float foldBlock(float* v, int count)
{
    for (int stride = kReduceBlock / 2; stride > 0; stride /= 2)
        for (int i = 0; i < stride; ++i)
            if (i + stride < count)
                v[i] += v[i + stride];
    return count > 0 ? v[0] : 0.f;
}

/**
 * Root mean square of the free vertices' gradient, scaled by the peak first so tiny and huge gradients both survive
 * float range.
 */
float freeRms(const std::vector<glm::vec3>& g, const std::vector<uint8_t>& pinned, std::vector<float>& tmp)
{
    const int n = int(g.size());
    float peak = 0.f;
    int free = 0;
    for (int i = 0; i < n; ++i)
    {
        peak = std::max({peak, std::abs(g[size_t(i)].x), std::abs(g[size_t(i)].y), std::abs(g[size_t(i)].z)});
        free += pinned.empty() || !pinned[size_t(i)];
    }
    const float tiny = std::numeric_limits<float>::min();
    if (!(peak > 0.f))
        return tiny;
    tmp.resize(size_t(n));
    for (int i = 0; i < n; ++i)
    {
        const glm::vec3 s = g[size_t(i)] / peak;
        tmp[size_t(i)] = glm::dot(s, s);
    }
    const double sum = fixedSum(tmp.data(), n);
    const float meanSquare = float(sum / double(std::max(1, free * 3)));
    return std::max(peak * std::sqrt(std::max(meanSquare, tiny)), tiny);
}
} // namespace

double fixedSum(const float* values, int count, int stride)
{
    float block[kReduceBlock];
    double total = 0.0;
    for (int b = 0; b < count; b += kReduceBlock)
    {
        const int m = std::min(kReduceBlock, count - b);
        for (int i = 0; i < m; ++i)
            block[i] = values[size_t(b + i) * size_t(stride)];
        total += double(foldBlock(block, m));
    }
    return total;
}

std::unique_ptr<Network> Network::load(const std::filesystem::path& file, std::string* error)
{
    auto fail = [&](const std::string& why) -> std::unique_ptr<Network> {
        if (error)
            *error = paths::toUtf8(file) + ": " + why;
        return nullptr;
    };
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return fail("cannot be opened");
    char magic[4] = {};
    uint32_t version = 0, width = 0, depth = 0, inputs = 0;
    float initialScale = 0.f;
    if (!in.read(magic, 4) || std::memcmp(magic, kMagic, 4) != 0 || !readValue(in, version) || !readValue(in, width) ||
        !readValue(in, depth) || !readValue(in, inputs) || !readValue(in, initialScale))
        return fail("not a NeDO network");
    if (version != kVersion || inputs != uint32_t(kInputs) || width == 0 || width > 1024 || depth > 16 ||
        !(initialScale > 0.f))
        return fail("unsupported network version or layout");
    auto net = std::make_unique<Network>();
    const int w = int(width);
    net->mWidth = w;
    net->mInitialScale = initialScale;
    bool ok = readLinear(in, net->encoder1, w, kInputs) && readLinear(in, net->encoder2, w, w);
    net->blocks.resize(depth);
    for (Block& b : net->blocks)
        ok = ok && readNorm(in, b.norm1, w) && readLinear(in, b.projection, w, w) && readNorm(in, b.norm2, w) &&
             readLinear(in, b.mlp1, 4 * w, w) && readLinear(in, b.mlp2, w, 4 * w);
    ok = ok && readNorm(in, net->outputNorm, w) && readLinear(in, net->direction1, w, w) &&
         readLinear(in, net->direction2, 3, w) && readLinear(in, net->scale1, w, w) && readLinear(in, net->scale2, 3, w);
    if (!ok)
        return fail("truncated");
    return net;
}

bool Network::save(const std::filesystem::path& file, std::string* error) const
{
    std::ofstream out(file, std::ios::binary);
    if (!out)
    {
        if (error)
            *error = paths::toUtf8(file) + ": cannot be written";
        return false;
    }
    out.write(kMagic, 4);
    writeValue(out, kVersion);
    writeValue(out, uint32_t(mWidth));
    writeValue(out, uint32_t(blocks.size()));
    writeValue(out, uint32_t(kInputs));
    writeValue(out, mInitialScale);
    const std::vector<float> p = packed();
    out.write(reinterpret_cast<const char*>(p.data()), std::streamsize(p.size() * sizeof(float)));
    return bool(out);
}

std::vector<float> Network::packed() const
{
    std::vector<float> out;
    appendLinear(out, encoder1);
    appendLinear(out, encoder2);
    for (const Block& b : blocks)
    {
        appendNorm(out, b.norm1);
        appendLinear(out, b.projection);
        appendNorm(out, b.norm2);
        appendLinear(out, b.mlp1);
        appendLinear(out, b.mlp2);
    }
    appendNorm(out, outputNorm);
    appendLinear(out, direction1);
    appendLinear(out, direction2);
    appendLinear(out, scale1);
    appendLinear(out, scale2);
    return out;
}

Graph Graph::fromEdges(int vertexCount, const std::vector<std::array<int, 2>>& edges)
{
    std::vector<std::vector<int>> adj(size_t(std::max(0, vertexCount)));
    for (int i = 0; i < vertexCount; ++i)
        adj[size_t(i)].push_back(i);
    for (const auto& e : edges)
    {
        if (e[0] < 0 || e[1] < 0 || e[0] >= vertexCount || e[1] >= vertexCount || e[0] == e[1])
            continue;
        adj[size_t(e[0])].push_back(e[1]);
        adj[size_t(e[1])].push_back(e[0]);
    }
    Graph g;
    g.rowPtr.assign(size_t(vertexCount) + 1, 0);
    for (int i = 0; i < vertexCount; ++i)
    {
        std::vector<int>& a = adj[size_t(i)];
        std::sort(a.begin(), a.end());
        a.erase(std::unique(a.begin(), a.end()), a.end());
        g.rowPtr[size_t(i) + 1] = g.rowPtr[size_t(i)] + int(a.size());
    }
    g.neighbors.reserve(size_t(g.rowPtr.back()));
    for (const auto& a : adj)
        g.neighbors.insert(g.neighbors.end(), a.begin(), a.end());
    return g;
}

void History::reset(int vertexCount, float initialScale)
{
    lastGradient.assign(size_t(std::max(0, vertexCount)), glm::vec3(0.f));
    lastUpdate.assign(size_t(std::max(0, vertexCount)), glm::vec3(0.f));
    logScale = glm::vec3(std::log(initialScale));
}

void History::commit(const std::vector<glm::vec3>& applied)
{
    if (applied.size() == lastUpdate.size())
        lastUpdate = applied;
}

void propose(const Network& net, const Graph& graph, const std::vector<glm::vec3>& gradient,
             const std::vector<uint8_t>& pinned, History& history, std::vector<glm::vec3>& update, Scratch& scratch)
{
    LILA_ZONE();
    const int n = int(gradient.size());
    const int w = net.width();
    update.assign(size_t(n), glm::vec3(0.f));
    if (n == 0 || w == 0 || graph.vertexCount() != n)
        return;
    if (!history.matches(n))
        history.reset(n, net.initialScale());
    auto isPinned = [&](int i) { return !pinned.empty() && pinned[size_t(i)]; };

    std::vector<glm::vec3> raw(gradient);
    for (int i = 0; i < n; ++i)
        if (isPinned(i))
            raw[size_t(i)] = glm::vec3(0.f);
    const float rms = freeRms(raw, pinned, scratch.pooled);
    const glm::vec3 updateScale = glm::max(glm::exp(history.logScale), glm::vec3(std::numeric_limits<float>::min()));

    scratch.hidden.resize(size_t(n) * size_t(w));
    scratch.normed.resize(size_t(n) * size_t(w));
    scratch.direction.resize(size_t(n));
    float* hidden = scratch.hidden.data();
    float* normed = scratch.normed.data();
    const Block* first = net.blocks.empty() ? nullptr : &net.blocks.front();

    // Every layer runs on blocks of vertices as matrix products; per-vertex values stay contiguous.
    constexpr int kBlock = 64;
    tbb::parallel_for(tbb::blocked_range<int>(0, n, kBlock), [&](const tbb::blocked_range<int>& r) {
        const int count = r.end() - r.begin();
        std::vector<float> f(size_t(kInputs) * size_t(count)), tmp(size_t(w) * size_t(count));
        for (int i = r.begin(); i != r.end(); ++i)
        {
            float* fi = f.data() + size_t(i - r.begin()) * kInputs;
            const glm::vec3 g = raw[size_t(i)] / rms;
            const glm::vec3 lg = isPinned(i) ? glm::vec3(0.f) : history.lastGradient[size_t(i)] / rms;
            const glm::vec3 lu = isPinned(i) ? glm::vec3(0.f) : history.lastUpdate[size_t(i)] / updateScale;
            for (int k = 0; k < 3; ++k)
            {
                fi[k] = softClip(g[k]);
                fi[3 + k] = softClip(lg[k]);
                fi[6 + k] = softClip(lu[k]);
            }
        }
        denseBlock(net.encoder1, f.data(), count, tmp.data());
        for (float& v : tmp)
            v = silu(v);
        float* h = hidden + size_t(r.begin()) * size_t(w);
        denseBlock(net.encoder2, tmp.data(), count, h);
        if (first)
            for (int i = r.begin(); i != r.end(); ++i)
                layerNorm(first->norm1, hidden + size_t(i) * size_t(w), normed + size_t(i) * size_t(w));
    });

    for (size_t bi = 0; bi < net.blocks.size(); ++bi)
    {
        const Block& b = net.blocks[bi];
        const Block* next = bi + 1 < net.blocks.size() ? &net.blocks[bi + 1] : nullptr;
        // The block writes hidden in place but reads only normed, so one pass per block is safe; the next block's
        // normed is written to a second buffer and swapped in after.
        std::vector<float> nextNormed(next ? size_t(n) * size_t(w) : 0);
        tbb::parallel_for(tbb::blocked_range<int>(0, n, kBlock), [&](const tbb::blocked_range<int>& r) {
            const int count = r.end() - r.begin();
            std::vector<float> mean(size_t(w) * size_t(count), 0.f), tmp(size_t(w) * size_t(count)),
                wide(size_t(4 * w) * size_t(count));
            for (int i = r.begin(); i != r.end(); ++i)
            {
                float* m = mean.data() + size_t(i - r.begin()) * size_t(w);
                const int begin = graph.rowPtr[size_t(i)], end = graph.rowPtr[size_t(i) + 1];
                for (int k = begin; k < end; ++k)
                {
                    const float* src = normed + size_t(graph.neighbors[size_t(k)]) * size_t(w);
                    for (int c = 0; c < w; ++c)
                        m[c] += src[c];
                }
                const float inv = 1.f / float(std::max(1, end - begin));
                for (int c = 0; c < w; ++c)
                    m[c] *= inv;
            }
            float* h = hidden + size_t(r.begin()) * size_t(w);
            denseBlock(b.projection, mean.data(), count, tmp.data());
            for (size_t k = 0; k < tmp.size(); ++k)
                h[k] += tmp[k];
            for (int j = 0; j < count; ++j)
                layerNorm(b.norm2, h + size_t(j) * size_t(w), tmp.data() + size_t(j) * size_t(w));
            denseBlock(b.mlp1, tmp.data(), count, wide.data());
            for (float& v : wide)
                v = gelu(v);
            denseBlock(b.mlp2, wide.data(), count, tmp.data());
            for (size_t k = 0; k < tmp.size(); ++k)
                h[k] += tmp[k];
            if (next)
                for (int i = r.begin(); i != r.end(); ++i)
                    layerNorm(next->norm1, hidden + size_t(i) * size_t(w), nextNormed.data() + size_t(i) * size_t(w));
        });
        if (next)
            std::copy(nextNormed.begin(), nextNormed.end(), scratch.normed.begin());
    }

    // Output norm (into normed, for pooling) and the direction head.
    tbb::parallel_for(tbb::blocked_range<int>(0, n, kBlock), [&](const tbb::blocked_range<int>& r) {
        const int count = r.end() - r.begin();
        std::vector<float> tmp(size_t(w) * size_t(count)), d(size_t(3) * size_t(count));
        for (int i = r.begin(); i != r.end(); ++i)
            layerNorm(net.outputNorm, hidden + size_t(i) * size_t(w), normed + size_t(i) * size_t(w));
        denseBlock(net.direction1, normed + size_t(r.begin()) * size_t(w), count, tmp.data());
        for (float& v : tmp)
            v = silu(v);
        denseBlock(net.direction2, tmp.data(), count, d.data());
        for (int j = 0; j < count; ++j)
            scratch.direction[size_t(r.begin() + j)] = glm::vec3(std::tanh(d[size_t(3 * j)]), std::tanh(d[size_t(3 * j + 1)]),
                                                                 std::tanh(d[size_t(3 * j + 2)]));
    });

    // Global mean pool, channel by channel in the fixed order, then the scale head.
    std::vector<float> pooled(static_cast<size_t>(w)), tmp(static_cast<size_t>(w));
    for (int c = 0; c < w; ++c)
        pooled[size_t(c)] = float(fixedSum(normed + c, n, w) / double(n));
    dense(net.scale1, pooled.data(), tmp.data());
    for (float& v : tmp)
        v = silu(v);
    float l[3];
    dense(net.scale2, tmp.data(), l);
    for (int k = 0; k < 3; ++k)
    {
        const float controller = 2.f * std::tanh(l[k] / 2.f) - 1.f;
        history.logScale[k] = std::max(history.logScale[k] + controller, kMinLogScale);
    }
    const glm::vec3 scale = glm::exp(history.logScale);
    for (int i = 0; i < n; ++i)
        update[size_t(i)] = isPinned(i) ? glm::vec3(0.f) : scale * scratch.direction[size_t(i)];
    history.lastGradient = std::move(raw);
}

const Network* shipped()
{
    static std::unique_ptr<Network> model;
    static std::once_flag once;
    std::call_once(once, [] {
        std::string error;
        model = Network::load(paths::resourcesDir() / "models" / "nedo.lilanet", &error);
        if (!model)
            log::warn("NeDO solver unavailable: {}", error);
    });
    return model.get();
}
} // namespace lila::nedo
