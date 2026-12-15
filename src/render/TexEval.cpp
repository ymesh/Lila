#include "render/TexEval.h"
#include "render/PaintGpu.h"
#include "render/TexEvalInternal.h"

#include "core/Progress.h"
#include "tex/SlangRt.h"
#include "tex/TextRaster.h"

#include <optional>
#include <tbb/parallel_for.h>

namespace lila::render::texgpu
{
namespace
{
Route nativeRoute(const std::string& type, bool kernels = true)
{
    if (findNative(type))
        return Route::Registered;
    if (kernels && tex::hasNativeKernels(type) && tex::findNode(type))
        return Route::Kernels;
    if (type == "blur")
        return Route::Builtin;
    if (tex::nativeCpu(type))
        return Route::Cpu;
    return Route::None;
}

/**
 * Rewrites every OpSRem as a - (a / b) * b. Some drivers (NVIDIA 5080, seen in tests) evaluate OpSRem with a negative
 * dividend as an unsigned remainder, which breaks the wrapped cell lookups of every cellular node at the tile's edges.
 */
void rewriteSignedRemainder(std::vector<uint32_t>& code)
{
    constexpr uint32_t kSRem = 138, kSDiv = 135, kIMul = 132, kISub = 130;
    if (code.size() < 5)
        return;
    std::vector<uint32_t> out(code.begin(), code.begin() + 5);
    out.reserve(code.size() + 64);
    uint32_t bound = code[3];
    for (size_t i = 5; i < code.size();)
    {
        const uint32_t op = code[i] & 0xffffu, n = std::max<uint32_t>(code[i] >> 16, 1);
        if (op == kSRem && n == 5 && i + 5 <= code.size())
        {
            const uint32_t type = code[i + 1], result = code[i + 2], a = code[i + 3], b = code[i + 4];
            const uint32_t q = bound++, m = bound++;
            out.insert(out.end(), {(5u << 16) | kSDiv, type, q, a, b, (5u << 16) | kIMul, type, m, q, b, (5u << 16) | kISub, type, result, a, m});
        }
        else
            out.insert(out.end(), code.begin() + std::ptrdiff_t(i), code.begin() + std::ptrdiff_t(std::min(i + n, code.size())));
        i += n;
    }
    out[3] = bound;
    code = std::move(out);
}

/**
 * A fused pass as the GPU runs it: the arena and the output as 32-bit pairs, so each buffer can hold float4 texels (two
 * pairs) or half4 texels (one, descriptor flag bit 0), and the output written through texOut, which packs halves when
 * the header says so. Empty when the source isn't in the shape Plan.cpp emits; the pass then runs as written.
 */
std::string gpuSource(const std::string& source)
{
    static const std::string prelude = tex::kPrelude;
    static const std::string gpuPrelude = [] {
        std::string p = tex::kPrelude;
        auto swap = [&p](const std::string& from, const std::string& to) {
            const size_t at = p.find(from);
            if (at == std::string::npos)
                return false;
            p.replace(at, from.size(), to);
            return true;
        };
        bool ok = swap("    float4 uv;\n};", "    float4 uv;\n    uint4 info;\n};");
        ok = ok && swap("StructuredBuffer<float4> gArena;\nRWStructuredBuffer<float4> gOut;", R"(StructuredBuffer<uint2> gArena;
RWStructuredBuffer<uint2> gOut;

float4 texWords(uint2 a, uint2 b) { return float4(asfloat(a.x), asfloat(a.y), asfloat(b.x), asfloat(b.y)); }
float4 texHalves(uint2 q) { return float4(f16tof32(q.x), f16tof32(q.x >> 16), f16tof32(q.y), f16tof32(q.y >> 16)); }
void texOut(uint i, float4 v)
{
    if (gPass.info.x != 0)
        gOut[i] = uint2(f32tof16(v.x) | (f32tof16(v.y) << 16), f32tof16(v.z) | (f32tof16(v.w) << 16));
    else
    {
        gOut[2 * i] = asuint(v.xy);
        gOut[2 * i + 1] = asuint(v.zw);
    }
})");
        ok = ok && swap("float2 texel() { return gPass.res.zw; }\nfloat2 texResolution() { return gPass.res.xy; }",
                        "float2 texel() { return gPass.res.zw * gPass.uv.zw; }\nfloat2 texResolution() { return gPass.res.xy / gPass.uv.zw; }");
        // Buffer reads: half texels (descriptor flag 1), and regions (flag 2) holding part of a tile for a page, placed by
        // the gU slot in the flags' upper bits (its first texel x, y and the level's width, height), clamped at their edges.
        const size_t from = p.find("float4 texFetchBuf(uint slot, int2 p)");
        const std::string tail = "    return lerp(lerp(a, b, t.x), lerp(c, e, t.x), t.y);\n}\n";
        const size_t to = from == std::string::npos ? std::string::npos : p.find(tail, from);
        if (!ok || to == std::string::npos)
            return std::string();
        p.replace(from, to + tail.size() - from, R"(float4 texFetchAt(float4 d, uint i)
{
    if ((asuint(d.w) & 1u) != 0)
        return texHalves(gArena[asuint(d.x) + i]);
    return texWords(gArena[asuint(d.x) + 2 * i], gArena[asuint(d.x) + 2 * i + 1]);
}

/** Where texel p of an n.x by n.y buffer sits: held to a region's edges, wrapped in a whole one. */
uint texIndex(int2 p, int2 n, bool region)
{
    // Nearly every read is inside, and integer division is dear on some GPUs.
    if (any(uint2(p) >= uint2(n)))
        p = region ? clamp(p, int2(0, 0), n - 1) : ((p % n) + n) % n;
    return uint(p.y * n.x + p.x);
}

float4 texFetchBuf(uint slot, int2 p)
{
    float4 d = gU[slot];
    uint flags = asuint(d.w);
    bool region = (flags & 2u) != 0;
    if (region)
        p -= int2(gU[flags >> 8].xy);
    return texFetchAt(d, texIndex(p, int2(asuint(d.yz)), region));
}

float2 texBufSize(uint slot)
{
    float4 d = gU[slot];
    uint flags = asuint(d.w);
    return (flags & 2u) != 0 ? gU[flags >> 8].zw : float2(float(asuint(d.y)), float(asuint(d.z)));
}

float4 texReadBuf(uint slot, float2 uv)
{
    float4 d = gU[slot];
    uint flags = asuint(d.w);
    int2 n = int2(asuint(d.yz));
    bool region = (flags & 2u) != 0;
    float4 place = float4(0.0, 0.0, float2(n));
    if (region)
        place = gU[flags >> 8];
    float2 p = float2(uv.x, 1.0 - uv.y) * place.zw - 0.5;
    int2 origin = int2(place.xy);
    // On a texel's centre to within float rounding, as a pass reading its own texel is: one fetch instead of a blend of four.
    float2 nearest = round(p);
    if (all(abs(p - nearest) < place.zw * max(abs(uv), 1.0) * 5e-7))
        return texFetchAt(d, texIndex(int2(nearest) - origin, n, region));
    float2 f = floor(p);
    float2 t = p - f;
    int2 i = int2(f) - origin;
    float4 a = texFetchAt(d, texIndex(i, n, region));
    float4 b = texFetchAt(d, texIndex(i + int2(1, 0), n, region));
    float4 c = texFetchAt(d, texIndex(i + int2(0, 1), n, region));
    float4 e = texFetchAt(d, texIndex(i + int2(1, 1), n, region));
    return lerp(lerp(a, b, t.x), lerp(c, e, t.x), t.y);
}
)");
        return p;
    }();
    if (gpuPrelude.empty())
        return {};
    const size_t at = source.find(prelude);
    const std::string store = "    gOut[id.y * w + id.x] = ";
    const size_t out = source.find(store);
    if (at == std::string::npos || out == std::string::npos)
        return {};
    const size_t end = source.find(";\n", out);
    if (end == std::string::npos)
        return {};
    std::string s = source;
    s.replace(end, 1, ");");
    s.replace(out, store.size(), "    texOut(id.y * w + id.x, ");
    s.replace(at, prelude.size(), gpuPrelude);
    return s;
}

/** SPIR-V for Slang source, compiled once per hash for the life of the process. */
Code spirvFor(const std::string& source, uint64_t hash, bool& compiled, std::string& err)
{
    Shared& s = shared();
    {
        std::scoped_lock lock(s.mutex);
        if (auto it = s.spirv.find(hash); it != s.spirv.end())
        {
            ++s.hits;
            compiled = false;
            return it->second;
        }
    }
    std::vector<uint32_t> code = tex::slangrt::spirv(source, &err);
    if (code.empty())
        return nullptr;
    rewriteSignedRemainder(code);
    auto ptr = std::make_shared<const std::vector<uint32_t>>(std::move(code));
    std::scoped_lock lock(s.mutex);
    ++s.compiles;
    compiled = true;
    return s.spirv.emplace(hash, ptr).first->second;
}

void releaseShared(VulkanContext& vk)
{
    Shared& s = shared();
    std::vector<std::shared_ptr<Evaluator::State>> live;
    {
        std::scoped_lock lock(s.mutex);
        for (auto& w : s.live)
            if (auto p = w.lock())
                live.push_back(std::move(p));
        s.live.clear();
        for (auto& p : live)
            s.live.push_back(p);
    }
    for (auto& st : live)
        st->release(vk);
    for (auto& [name, k] : s.kernels)
        compute::destroy(vk, k.layout);
    s.kernels.clear();
    compute::destroy(vk, s.passLayout);
    s.passLayout = VK_NULL_HANDLE;
    if (s.setLayout)
        vkDestroyDescriptorSetLayout(vk.device, s.setLayout, nullptr);
    s.setLayout = VK_NULL_HANDLE;
}

void installStopHook()
{
    static std::once_flag once;
    std::call_once(once, [] { Renderer::get().addStopHook([](VulkanContext& vk) { releaseShared(vk); }); });
}
} // namespace

void releaseCompiled()
{
    {
        Shared& s = shared();
        std::scoped_lock lock(s.mutex);
        s.spirv.clear();
    }
    tex::slangrt::releaseIdleSessions();
}

// Leaked on purpose: evaluators may be dropped during static destruction.
Shared& shared()
{
    static Shared* s = new Shared;
    return *s;
}

VkPipeline kernel(VulkanContext& vk, const char* file, const char* entry, uint32_t push, VkPipelineLayout& layout)
{
    Kernel& k = shared().kernels[entry];
    if (!k.layout)
    {
        std::string err;
        k.code = compute::loadSpirv(file, &err);
        if (k.code.empty())
            throw std::runtime_error("texture graph GPU: " + err);
        k.hash = compute::spirvHash(k.code);
        k.push = push;
        k.layout = compute::pipelineLayout(vk, push, kCompute);
    }
    layout = k.layout;
    return compute::sharedPipelines().get(vk, k.layout, compute::layoutKey(push, kCompute), k.code, k.hash, entry);
}

void ensurePassLayout(VulkanContext& vk)
{
    Shared& s = shared();
    static std::mutex m;
    std::scoped_lock lock(m);
    if (s.passLayout)
        return;
    VkDescriptorSetLayoutBinding b[4]{};
    for (uint32_t i = 0; i < 4; ++i)
    {
        b[i].binding = i;
        b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = kCompute;
    }
    VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ci.bindingCount = 4;
    ci.pBindings = b;
    if (vkCreateDescriptorSetLayout(vk.device, &ci, nullptr, &s.setLayout) != VK_SUCCESS)
        throw std::runtime_error("texture graph GPU: cannot create the pass descriptor layout");
    s.passLayout = compute::pipelineLayout(vk, 0, kCompute, std::span(&s.setLayout, 1));
}

void dispatchLinear(VkCommandBuffer cmd, uint64_t items)
{
    const uint64_t groups = std::max<uint64_t>((items + 63) / 64, 1);
    const uint32_t gx = uint32_t(std::min<uint64_t>(groups, 65535));
    vkCmdDispatch(cmd, gx, uint32_t((groups + gx - 1) / gx), 1);
}

uint32_t groupsX(uint64_t items)
{
    return uint32_t(std::min<uint64_t>(std::max<uint64_t>((items + 63) / 64, 1), 65535));
}

NativeGpuFn findNative(const std::string& type)
{
    Shared& s = shared();
    std::scoped_lock lock(s.mutex);
    auto it = s.natives.find(type);
    return it == s.natives.end() ? NativeGpuFn() : it->second;
}

namespace
{
/** Tells the user, once per node type, that a GPU evaluation runs this native on the CPU, which stalls the viewport. */
void warnCpuRoute(const std::string& type, const std::string& why)
{
    static std::mutex mutex;
    static std::set<std::string> warned;
    {
        std::scoped_lock lock(mutex);
        if (!warned.insert(type).second)
            return;
    }
    log::warn("texture graph: {} runs on the CPU, not the GPU, so texture sets using it are slow and stall the viewport ({})", type, why);
}

/** Picks a native pass's route and, for kernels, compiles its steps. Empty or why it can't run. */
std::string prepareNative(Prepared& prep, const Plan& plan, size_t i)
{
    const Pass& p = plan.passes[i];
    Route route = nativeRoute(p.nativeType);
    std::string cpuWhy = "it has no GPU form";
    if (route == Route::Kernels)
    {
        const BufferDesc& out = plan.buffers.at(size_t(p.output));
        auto param = [&](const std::string& id, int c) {
            auto it = p.paramSlots.find(id);
            return it == p.paramSlots.end() ? 0.0f : plan.uniforms[size_t(it->second) * 4 + size_t(c)];
        };
        tex::NativeSchedule sched = tex::nativeSchedule(p.nativeType, out.width > 0 ? out.width : plan.width, out.height > 0 ? out.height : plan.height, param);
        std::vector<std::pair<Code, uint64_t>> steps;
        for (const tex::NativeStep& st : sched.steps)
        {
            std::string err;
            const std::string source = tex::nativeKernelSource(sched.file, st.entry, &err);
            if (source.empty())
            {
                cpuWhy = err;
                steps.clear();
                break;
            }
            const uint64_t hash = tex::hash64(source);
            bool compiled = false;
            Code code = spirvFor(source, hash, compiled, err);
            if (!code)
                return "native kernel " + sched.file + "." + st.entry + " failed to compile:\n" + err;
            ++(compiled ? prep.compiled : prep.cached);
            steps.emplace_back(std::move(code), hash);
        }
        if (steps.empty())
            route = nativeRoute(p.nativeType, false);
        else
        {
            VkDeviceSize texels = 0;
            for (const auto& sc : sched.scratch)
                texels += (VkDeviceSize(sc[0]) * VkDeviceSize(sc[1]) + 15) & ~VkDeviceSize(15);
            prep.scratchTexels = std::max(prep.scratchTexels, texels);
            prep.schedules[i] = std::move(sched);
            prep.stepCode[i] = std::move(steps);
        }
    }
    if (route == Route::None)
        return "no implementation of native node " + p.nativeType;
    if (route == Route::Cpu)
        warnCpuRoute(p.nativeType, cpuWhy);
    prep.routes[i] = route;
    return {};
}
} // namespace

namespace
{
/** The status bar's progress title while a plan's shaders compile. */
constexpr const char* kCompilingTitle = "Compiling texture shaders";
/** Most texels one Image node file keeps on the GPU: 3 GB as floats, leaving room in a 4 GB buffer for the plan's own. */
constexpr size_t kMaxImageTexels = size_t(3) << 26;

/** Fused passes whose SPIR-V this process has not compiled yet. */
size_t uncompiledPasses(const Plan& plan, const Prepared& prep)
{
    Shared& s = shared();
    std::scoped_lock lock(s.mutex);
    size_t n = 0;
    for (size_t i = 0; i < plan.passes.size(); ++i)
        if (plan.passes[i].kind != PassKind::Native && !s.spirv.contains(prep.codeHash[i]))
            ++n;
    return n;
}

/**
 * Has the driver build the plan's compute pipelines here, on the calling (worker) thread: built in a render-thread slice,
 * each new one stalls every viewport for as long as the driver takes, which can be most of a second.
 */
void createPipelines(const Plan& plan, const Prepared& prep, std::optional<progress::Scope>& compiling)
{
    LILA_ZONE();
    std::shared_lock deviceUse(compute::offThreadDeviceUse());
    VulkanContext* vk = Renderer::get().context();
    if (!vk)
        return;
    const uint64_t passKey = compute::layoutKey(0, kCompute, "texgraph");
    std::vector<std::tuple<const std::vector<uint32_t>*, uint64_t, const char*>> todo;
    for (size_t i = 0; i < plan.passes.size(); ++i)
    {
        const Pass& p = plan.passes[i];
        if (p.kind != PassKind::Native && prep.code[i] && !compute::sharedPipelines().contains(passKey, p.hash, p.entry.c_str()))
            todo.emplace_back(prep.code[i].get(), p.hash, p.entry.c_str());
        for (const auto& [code, hash] : prep.stepCode[i])
            if (code && !compute::sharedPipelines().contains(passKey, hash, "texMain"))
                todo.emplace_back(code.get(), hash, "texMain");
    }
    if (todo.empty())
        return;
    if (compiling)
        compiling->setTotal(compiling->total() + double(todo.size()));
    else
        compiling.emplace(kCompilingTitle, double(todo.size()), progress::Silent);
    ensurePassLayout(*vk);
    tbb::parallel_for(size_t(0), todo.size(), size_t(1), [&](size_t i) {
        const auto& [code, hash, entry] = todo[i];
        try
        {
            compute::sharedPipelines().get(*vk, shared().passLayout, passKey, *code, hash, entry);
            compiling->step();
        }
        catch (const std::exception&)
        {
            // The render thread retries when it records the pass and reports the failure there.
        }
    });
}
} // namespace

// -------------------------------------------------------------------------------------------------------- Evaluator

Evaluator::Evaluator() : m(std::make_shared<State>())
{
    installStopHook();
    Shared& s = shared();
    std::scoped_lock lock(s.mutex);
    std::erase_if(s.live, [](const std::weak_ptr<State>& w) { return w.expired(); });
    s.live.push_back(m);
}

Evaluator::~Evaluator()
{
    Renderer& r = Renderer::get();
    if (r.running())
        r.runTask([st = m](VulkanContext& vk) {
            st->release(vk);
            return true;
        });
}

namespace
{
std::shared_ptr<const image::Image> blackImage()
{
    static auto black = std::make_shared<const image::Image>(image::Image{1, 1, {0.0f, 0.0f, 0.0f, 1.0f}});
    return black;
}
} // namespace

namespace
{
/** Compiles the plan's passes (blocking) and makes their pipelines, into prep. Empty, or why the plan can't run. */
std::string compilePlan(const Plan& plan, std::unique_ptr<Prepared>& prep)
{
    prep = std::make_unique<Prepared>();
    prep->code.resize(plan.passes.size());
    prep->codeHash.resize(plan.passes.size());
    std::vector<std::string> gpuForms(plan.passes.size());
    prep->gpuForm = true;
    for (size_t i = 0; i < plan.passes.size() && prep->gpuForm; ++i)
        if (plan.passes[i].kind == PassKind::Fused)
        {
            gpuForms[i] = gpuSource(plan.passes[i].source);
            prep->gpuForm = !gpuForms[i].empty();
        }
    prep->routes.assign(plan.passes.size(), Route::None);
    prep->schedules.resize(plan.passes.size());
    prep->stepCode.resize(plan.passes.size());
    for (size_t i = 0; i < plan.passes.size(); ++i)
        if (plan.passes[i].kind == PassKind::Native)
            if (std::string err = prepareNative(*prep, plan, i); !err.empty())
                return err;
    // The other passes compile side by side: each is seconds of Slang the first time it is seen.
    for (size_t i = 0; i < plan.passes.size(); ++i)
        if (plan.passes[i].kind != PassKind::Native)
            prep->codeHash[i] = prep->gpuForm ? tex::hash64(gpuForms[i]) : plan.passes[i].hash;
    std::optional<progress::Scope> compiling;
    if (const size_t n = uncompiledPasses(plan, *prep))
        compiling.emplace(kCompilingTitle, double(n), progress::Silent);
    std::vector<std::string> errors(plan.passes.size());
    std::vector<uint8_t> fresh(plan.passes.size(), 0);
    tbb::parallel_for(size_t(0), plan.passes.size(), size_t(1), [&](size_t i) {
        const Pass& p = plan.passes[i];
        if (p.kind == PassKind::Native)
            return;
        bool compiled = false;
        prep->code[i] = spirvFor(prep->gpuForm ? gpuForms[i] : p.source, prep->codeHash[i], compiled, errors[i]);
        fresh[i] = compiled ? 1 : 0;
        if (compiled && compiling)
            compiling->step();
    });
    for (size_t i = 0; i < plan.passes.size(); ++i)
    {
        const Pass& p = plan.passes[i];
        if (p.kind == PassKind::Native)
            continue;
        if (!prep->code[i])
            return "pass for " + p.node + " failed to compile:\n" + errors[i];
        ++(fresh[i] ? prep->compiled : prep->cached);
    }
    createPipelines(plan, *prep, compiling);
    compiling.reset();
    return {};
}
} // namespace

std::string precompile(const tex::Plan& plan)
{
    LILA_ZONE();
    if (!plan.error.empty())
        return plan.error;
    if (plan.passes.empty())
        return "the plan has no passes";
    std::unique_ptr<Prepared> prep;
    return compilePlan(plan, prep);
}

std::string Evaluator::setPlan(Plan plan, Inputs inputs, std::vector<StoreTarget> stores)
{
    LILA_ZONE();
    if (!plan.error.empty())
        return plan.error;
    if (plan.passes.empty())
        return "the plan has no passes";
    std::unique_ptr<Prepared> prep;
    if (std::string err = compilePlan(plan, prep); !err.empty())
        return err;

    // Buffers no pass touches and no output names (those of outputs another evaluation makes) take no room and load nothing.
    prep->unused.assign(plan.buffers.size(), 1);
    for (const Pass& p : plan.passes)
    {
        prep->unused[size_t(p.output)] = 0;
        for (int r : p.reads)
            prep->unused[size_t(r)] = 0;
        for (const auto& [id, r] : p.inputBuffers)
            prep->unused[size_t(r)] = 0;
    }
    for (const auto& [name, id] : plan.outputs)
        prep->unused[size_t(id)] = 0;

    std::vector<std::string> warnings;
    prep->sizes.resize(plan.buffers.size());
    for (const BufferDesc& b : plan.buffers)
    {
        if (prep->unused[size_t(b.id)])
        {
            prep->sizes[size_t(b.id)] = {1, 1};
            continue;
        }
        std::pair<int, int> size{b.width, b.height};
        if (b.kind == BufferKind::Image)
        {
            std::shared_ptr<const image::Image> img = blackImage();
            if (tex::generatedSource(b.name))
            {
                std::string err;
                std::shared_ptr<const image::Image> drawn = tex::textSourceImage(b.name, &err);
                if (drawn->width > 0)
                    img = std::move(drawn);
                if (!err.empty())
                    warnings.push_back("text: " + err);
            }
            else if (!b.name.empty())
            {
                const fs::path path = tex::resolveImagePath(tex::imageForTile(b.name, inputs.uvOffset), inputs.imageRoot);
                std::error_code ec;
                const fs::file_time_type time = fs::last_write_time(path, ec);
                // Cached per plan size: each plan keeps only the copy it samples, not the whole file.
                const std::string key = path.string() + "@" + std::to_string(plan.width) + "x" + std::to_string(plan.height) + (b.mips ? "+mips" : "");
                std::optional<LoadedImage> cached;
                {
                    std::scoped_lock lock(m->mutex);
                    if (auto it = m->imageCache.find(key); it != m->imageCache.end() && !ec && it->second.time == time)
                        cached = it->second;
                }
                if (!cached)
                {
                    std::string err, fitted;
                    image::Image read = tex::fitSourceImage(tex::readSourceFile(path, plan.width, plan.height, &err), b.name, plan.width, plan.height, kMaxImageTexels, &fitted);
                    if (read.width > 0)
                    {
                        uint32_t flags = 0;
                        if (b.mips)
                            read = tex::withMipLevels(read, flags);
                        cached = LoadedImage{time, std::make_shared<const image::Image>(std::move(read)), fitted, flags};
                        std::scoped_lock lock(m->mutex);
                        m->imageCache[key] = *cached;
                    }
                    else
                        warnings.push_back("image " + b.name + ": " + (err.empty() ? "can't read" : err));
                }
                if (cached)
                {
                    img = cached->image;
                    if (cached->flags)
                        prep->imageFlags[b.id] = cached->flags;
                    if (!cached->warning.empty())
                        warnings.push_back(cached->warning);
                }
            }
            prep->images[b.id] = img;
            size = {img->width, img->height};
        }
        else if (b.kind == BufferKind::External)
        {
            size = {plan.width, plan.height};
            // A GPU image larger than the plan (a preview of a big tile) loads at the plan's size. CPU texels upload
            // as they are, so they keep their own size, as on the CPU.
            if (auto g = inputs.gpuExternals.find(b.name); g != inputs.gpuExternals.end() && g->second)
            {
                if (g->second->width() < plan.width || g->second->height() < plan.height)
                    size = {g->second->width(), g->second->height()};
            }
            else if (auto c = inputs.cpuExternals.find(b.name); c != inputs.cpuExternals.end() && c->second && c->second->width > 0)
                size = {c->second->width, c->second->height};
        }
        if (size.first < 1 || size.second < 1)
            size = {plan.width, plan.height};
        prep->sizes[size_t(b.id)] = size;
    }

    // Half texels for buffers that only fused passes touch and that don't need float precision: CPU externals and uv
    // fills (missing mesh maps) hold UDIM coordinates and 32-bit maps, so they stay float.
    prep->half.assign(plan.buffers.size(), 0);
    if (prep->gpuForm && inputs.halfBuffers)
    {
        std::vector<uint8_t> native(plan.buffers.size(), 0);
        for (const Pass& p : plan.passes)
            if (p.kind == PassKind::Native)
            {
                native[size_t(p.output)] = 1;
                for (int r : p.reads)
                    native[size_t(r)] = 1;
            }
        for (const BufferDesc& b : plan.buffers)
        {
            bool h = b.format != "rgba32f" && !native[size_t(b.id)];
            if (b.kind == BufferKind::External)
            {
                auto g = inputs.gpuExternals.find(b.name);
                h = h && g != inputs.gpuExternals.end() && g->second && g->second->format() != TextureFormat::R32F;
            }
            prep->half[size_t(b.id)] = h ? 1 : 0;
        }
    }

    prep->pagePass.assign(plan.passes.size(), 0);
    prep->regionExternal.assign(plan.buffers.size(), 0);
    prep->pageMargin.assign(plan.buffers.size(), 0);
    prep->pageHalf.assign(plan.buffers.size(), 0);
    if (inputs.pages)
    {
        if (!prep->gpuForm)
            return "the plan's passes can't run per page";
        if (!stores.empty())
            return "a pages plan has no stores";
        PageSplit split = splitPages(plan, inputs.pagesAtPlanSize);
        prep->pagePass = std::move(split.pass);
        prep->regionExternal = std::move(split.external);
        prep->pageMargin = std::move(split.margin);
        for (size_t b = 0; b < plan.buffers.size(); ++b)
            if (prep->regionExternal[b])
            {
                prep->sizes[b] = {1, 1};
                prep->half[b] = 0;
                prep->pageHalf[b] = inputs.halfRegions.contains(plan.buffers[b].name) && plan.buffers[b].format != "rgba32f";
            }
        for (size_t i = 0; i < plan.passes.size(); ++i)
            if (prep->pagePass[i])
            {
                const size_t out = size_t(plan.passes[i].output);
                prep->pageHalf[out] = prep->half[out];
                prep->sizes[out] = {1, 1};
                prep->half[out] = 0;
            }
    }

    prep->storeSources.resize(stores.size());
    for (size_t t = 0; t < stores.size(); ++t)
        for (size_t c = 0; c < 4; ++c)
        {
            const std::string& name = stores[t].channels[c].output;
            if (name.empty())
            {
                prep->storeSources[t][c] = -1;
                continue;
            }
            auto it = plan.outputs.find(name);
            if (it == plan.outputs.end())
                return "the plan has no output " + name;
            prep->storeSources[t][c] = it->second;
        }

    prep->plan = std::move(plan);
    prep->inputs = std::move(inputs);
    prep->stores = std::move(stores);
    prep->warnings = std::move(warnings);
    std::scoped_lock lock(m->mutex);
    m->pending = std::move(prep);
    m->pendingExternals.reset();
    m->done = false;
    return {};
}

bool Evaluator::State::settle(VulkanContext& vk, uint64_t timeoutNs)
{
    if (!sub.busy())
        return true;
    try
    {
        if (!sub.poll(vk, timeoutNs))
            return false;
    }
    catch (...)
    {
        for (compute::Buffer& b : sliceTemps)
            compute::destroy(vk, b);
        sliceTemps.clear();
        throw;
    }
    for (compute::Buffer& b : sliceTemps)
        compute::destroy(vk, b);
    sliceTemps.clear();
    double ms = sub.gpuMs();
    if (slicePredicted <= 0.0 && sliceLoaded > 0 && ms > 0.5)
        loadRate = std::clamp(compute::adaptRate(loadRate, double(sliceLoaded) / loadRate, ms), 1.0e4, 1.0e8);
    if (slicePredicted > 1.0)
        rate = compute::adaptRate(rate, slicePredicted, ms);
    if (cpuNext)
    {
        ms += runCpuNative(vk);
        sliceDelta.passesRun += 1;
        cpuNext = false;
    }
    {
        std::scoped_lock lock(mutex);
        stats.passesRun += sliceDelta.passesRun;
        stats.dispatches += sliceDelta.dispatches;
        stats.stores += sliceDelta.stores;
        stats.pipelinesCreated += sliceDelta.pipelinesCreated;
        stats.slices += 1;
        stats.gpuMs += ms;
        stats.texelsLoaded += sliceLoaded;
        stats.texelsComputed += sliceComputed;
        stats.texelsStored += sliceStored;
    }
    sliceDelta = {};
    if (!anyWork() && !regionQueue.empty())
        nextRegion();
    return true;
}

bool Evaluator::step(VulkanContext& vk, double budgetMs)
{
    LILA_ZONE();
    State& st = *m;
    // A slice in flight is waited on briefly, so the render thread goes back to drawing while the GPU works on it.
    constexpr uint64_t kPollNs = 1'000'000;
    if (!st.settle(vk, kPollNs))
        return false;
    st.adopt(vk.properties.limits.maxStorageBufferRange);
    {
        std::unique_ptr<std::map<std::string, GpuImageRef>> externals;
        {
            std::scoped_lock lock(st.mutex);
            externals = std::move(st.pendingExternals);
        }
        if (externals && st.cur)
        {
            st.cur->inputs.gpuExternals = std::move(*externals);
            st.refresh = true;
        }
    }
    // Once what is running has finished: starting over for each of a stroke's changes would never finish on a slow GPU.
    if (st.cur && !st.anyWork() && st.regionQueue.empty() && st.refresh.exchange(false))
        st.markExternals();
    auto pendingNow = [&] {
        std::scoped_lock lock(st.mutex);
        return st.pending != nullptr;
    };
    if (st.cur && !st.anyWork() && !st.regionQueue.empty())
        st.nextRegion();
    if (!st.cur || !st.anyWork())
    {
        st.wholeMade = st.cur != nullptr && !st.trimmed && st.arena.buffer;
        st.done = !pendingNow();
        return st.done;
    }
    if (st.trimmed)
    {
        st.dirtyAll();
        st.maskPages();
        st.trimmed = false;
    }
    st.allocate(vk);
    vkResetDescriptorPool(vk.device, st.pool, 0);
    st.framesUsed = 0;
    st.cpuNext = false;
    st.sliceLoaded = st.sliceComputed = st.sliceStored = 0;
    st.slicePredicted = 0.0;
    st.sliceDelta = {};
    try
    {
        st.sub.launch(vk, [&](VkCommandBuffer cmd) {
            if (!st.recordLoads(vk, cmd, st.sliceTemps, budgetMs))
                return;
            st.arenaFresh = false;
            if (st.uniformsDirty)
            {
                std::memcpy(st.uniformStaging.mapped, st.uniformValues.data(), st.uniformValues.size() * sizeof(float));
                vmaFlushAllocation(vk.allocator, st.uniformStaging.alloc, 0, VK_WHOLE_SIZE);
                compute::copy(cmd, st.uniformStaging, st.uniforms, st.uniformValues.size() * sizeof(float));
                st.uniformsDirty = false;
            }
            compute::memoryBarrier(cmd);
            st.slicePredicted = st.recordPasses(vk, cmd, budgetMs, st.sliceDelta);
            if (st.passIndex >= st.cur->plan.passes.size())
                st.recordStores(vk, cmd, st.sliceTemps, st.sliceDelta);
        });
    }
    catch (...)
    {
        for (compute::Buffer& b : st.sliceTemps)
            compute::destroy(vk, b);
        st.sliceTemps.clear();
        throw;
    }
    st.done = false;
    return false;
}

bool Evaluator::trim(VulkanContext& vk)
{
    State& st = *m;
    if (!idle() || !st.cur || !st.arena.buffer)
        return false;
    st.freeDevice(vk);
    st.trimmed = true;
    st.arenaFresh = true;
    return true;
}

void Evaluator::release(VulkanContext& vk)
{
    m->release(vk);
    m->wholeMade = false;
}

void Evaluator::wake()
{
    if (!m->trimmed)
        return;
    m->wholeMade = false;
    m->dirtyAll();
    m->maskPages();
    m->done = false;
}

void Evaluator::setExternals(std::map<std::string, GpuImageRef> externals)
{
    std::scoped_lock lock(m->mutex);
    m->pendingExternals = std::make_unique<std::map<std::string, GpuImageRef>>(std::move(externals));
    m->done = false;
}

void Evaluator::refreshExternals()
{
    m->refresh = true;
    m->done = false;
}

bool Evaluator::takeStored(std::array<float, 4>& uv)
{
    State& st = *m;
    if (st.stored.empty())
        return false;
    uv = {st.stored.x0, st.stored.y0, st.stored.x1, st.stored.y1};
    st.stored = {};
    return true;
}

void Evaluator::storeAgain(const std::array<float, 4>& uv)
{
    State& st = *m;
    if (!st.cur)
        return;
    const Rect r{uv[0], uv[1], uv[2], uv[3]};
    for (size_t t = 0; t < st.storeDirty.size(); ++t)
    {
        st.storeRect[t] = st.storeDirty[t] ? st.storeRect[t].unite(r) : r;
        st.storeDirty[t] = 1;
    }
    st.done = false;
}

bool Evaluator::idle() const
{
    std::scoped_lock lock(m->mutex);
    return !m->pending && m->done;
}

Stats Evaluator::stats() const
{
    std::scoped_lock lock(m->mutex);
    return m->stats;
}

std::map<std::string, image::Image> Evaluator::readOutputs()
{
    Renderer& r = Renderer::get();
    if (!r.running())
        throw std::runtime_error("texture graph GPU: the renderer is not running");
    std::map<std::string, image::Image> out;
    std::shared_ptr<State> st = m;
    r.runTask([&out, st](VulkanContext& vk) {
         st->settle(vk, UINT64_MAX);
         if (!st->cur || !st->arena.buffer)
             return true;
         VkDeviceSize total = 0;
         std::vector<std::pair<std::string, VkDeviceSize>> places;
         for (const auto& [name, id] : st->cur->plan.outputs)
         {
             places.emplace_back(name, total);
             const auto [w, h] = st->cur->sizes[size_t(id)];
             total += VkDeviceSize(w) * VkDeviceSize(h) * st->elemBytes(size_t(id));
         }
         compute::Buffer host = compute::makeBuffer(vk, total, 0, compute::Host::Read);
         try
         {
             st->sub.run(vk, [&](VkCommandBuffer cmd) {
                 for (const auto& [name, at] : places)
                 {
                     const int id = st->cur->plan.outputs.at(name);
                     const auto [w, h] = st->cur->sizes[size_t(id)];
                     VkBufferCopy region{st->offset[size_t(id)] * kTexel, at, VkDeviceSize(w) * VkDeviceSize(h) * st->elemBytes(size_t(id))};
                     vkCmdCopyBuffer(cmd, st->arena.buffer, host.buffer, 1, &region);
                 }
             });
             vmaInvalidateAllocation(vk.allocator, host.alloc, 0, VK_WHOLE_SIZE);
             for (const auto& [name, at] : places)
             {
                 const size_t id = size_t(st->cur->plan.outputs.at(name));
                 const auto [w, h] = st->cur->sizes[id];
                 image::Image img{w, h, std::vector<float>(size_t(w) * size_t(h) * 4)};
                 const uint8_t* src = static_cast<const uint8_t*>(host.mapped) + at;
                 if (st->cur->half[id])
                     for (size_t i = 0; i < img.rgba.size(); ++i)
                     {
                         uint16_t h16;
                         std::memcpy(&h16, src + i * 2, 2);
                         img.rgba[i] = tex::paint::halfToFloat(h16);
                     }
                 else
                     std::memcpy(img.rgba.data(), src, img.rgba.size() * sizeof(float));
                 out[name] = std::move(img);
             }
         }
         catch (...)
         {
             compute::destroy(vk, host);
             throw;
         }
         compute::destroy(vk, host);
         return true;
     }).get();
    return out;
}

// -------------------------------------------------------------------------------------------------------- free functions

void registerNativeGpu(const std::string& type, NativeGpuFn fn)
{
    Shared& s = shared();
    std::scoped_lock lock(s.mutex);
    s.natives[type] = std::move(fn);
}

bool hasNativeGpu(const std::string& type)
{
    const Route r = nativeRoute(type);
    return r == Route::Registered || r == Route::Kernels || r == Route::Builtin;
}

void setMeshMapSource(MeshMapSource fn)
{
    Shared& s = shared();
    std::scoped_lock lock(s.mutex);
    s.meshMaps = std::move(fn);
}

GpuImageRef meshMap(const std::string& bakeProject, const std::string& map, int udim)
{
    MeshMapSource fn;
    {
        Shared& s = shared();
        std::scoped_lock lock(s.mutex);
        fn = s.meshMaps;
    }
    return fn && !bakeProject.empty() ? fn(bakeProject, map, udim) : nullptr;
}

void meshMapsChanged(const std::string& bakeProject)
{
    std::vector<std::function<void(const std::string&)>> fns;
    {
        Shared& s = shared();
        std::scoped_lock lock(s.mutex);
        for (auto& [id, fn] : s.listeners)
            fns.push_back(fn);
    }
    for (auto& fn : fns)
        fn(bakeProject);
}

int addMeshMapListener(std::function<void(const std::string& bakeProject)> fn)
{
    Shared& s = shared();
    std::scoped_lock lock(s.mutex);
    s.listeners[s.nextListener] = std::move(fn);
    return s.nextListener++;
}

void removeMeshMapListener(int id)
{
    Shared& s = shared();
    std::scoped_lock lock(s.mutex);
    s.listeners.erase(id);
}

namespace
{
/** The plan cut down to the passes the named outputs need. Outputs it drops that a kept pass reads become intermediates. */
Plan outputsOnly(const Plan& plan, std::span<const std::string> names)
{
    Plan p = plan;
    p.outputs.clear();
    std::vector<uint8_t> need(plan.buffers.size(), 0);
    for (const std::string& n : names)
    {
        const int id = plan.outputs.at(n);
        p.outputs[n] = id;
        need[size_t(id)] = 1;
    }
    std::vector<size_t> kept;
    for (size_t i = plan.passes.size(); i-- > 0;)
    {
        const Pass& pass = plan.passes[i];
        if (!need[size_t(pass.output)])
            continue;
        kept.push_back(i);
        for (int r : pass.reads)
            need[size_t(r)] = 1;
        for (const auto& [id, r] : pass.inputBuffers)
            need[size_t(r)] = 1;
    }
    p.passes.clear();
    for (auto i = kept.rbegin(); i != kept.rend(); ++i)
        p.passes.push_back(plan.passes[*i]);
    std::set<int> outs;
    for (const auto& [n, id] : p.outputs)
        outs.insert(id);
    for (BufferDesc& b : p.buffers)
        if (b.kind == BufferKind::Output && !outs.contains(b.id))
            b.kind = BufferKind::Intermediate;
    return p;
}

/** tex_formats.slang's kRGBA32F: float4 texels from the CPU, for tex_decode only. */
constexpr uint32_t kDecodeRgba32f = 6;

/**
 * Brings rect (of a levelWidth x levelHeight tile, clamped at its edges) of a CPU image into the arena at dst, as
 * recordImageRegion does for a GPU image. With no image it writes the uv fill a missing External reads as.
 */
void recordCpuRegion(VulkanContext& vk, VkCommandBuffer cmd, const image::Image* img, const float uvOffset[2], int levelWidth, int levelHeight,
                     const std::array<int, 4>& rect, VkDeviceAddress dst, uint32_t dstStride, std::vector<compute::Buffer>& temps)
{
    const int w = rect[2] - rect[0], h = rect[3] - rect[1];
    if (w <= 0 || h <= 0)
        return;
    levelWidth = std::max(levelWidth, 1);
    levelHeight = std::max(levelHeight, 1);
    // Each texel as the whole-plan path reads the image: bilinear at the texel's uv, wrapping at the edges.
    std::vector<float> texels(size_t(w) * size_t(h) * 4);
    tbb::parallel_for(0, h, [&](int y) {
        for (int x = 0; x < w; ++x)
        {
            float* t = &texels[(size_t(y) * size_t(w) + size_t(x)) * 4];
            const int lx = rect[0] + x, ly = rect[1] + y;
            if (!img)
            {
                const int cx = std::clamp(lx, 0, levelWidth - 1), cy = std::clamp(ly, 0, levelHeight - 1);
                t[0] = uvOffset[0] + (float(cx) + 0.5f) / float(levelWidth);
                t[1] = uvOffset[1] + 1.0f - (float(cy) + 0.5f) / float(levelHeight);
                t[2] = 0.0f;
                t[3] = 1.0f;
                continue;
            }
            const float px = (float(lx) + 0.5f) / float(levelWidth) * float(img->width) - 0.5f;
            const float py = (float(ly) + 0.5f) / float(levelHeight) * float(img->height) - 0.5f;
            const float fx = std::floor(px), fy = std::floor(py), ax = px - fx, ay = py - fy;
            auto wrap = [](int v, int n) { return ((v % n) + n) % n; };
            const int x0 = wrap(int(fx), img->width), x1 = wrap(int(fx) + 1, img->width);
            const int y0 = wrap(int(fy), img->height), y1 = wrap(int(fy) + 1, img->height);
            auto at = [&](int xx, int yy, int c) { return img->rgba[(size_t(yy) * size_t(img->width) + size_t(xx)) * 4 + size_t(c)]; };
            for (int c = 0; c < 4; ++c)
            {
                const float top = at(x0, y0, c) + (at(x1, y0, c) - at(x0, y0, c)) * ax;
                const float bottom = at(x0, y1, c) + (at(x1, y1, c) - at(x0, y1, c)) * ax;
                t[c] = top + (bottom - top) * ay;
            }
        }
    });
    compute::Buffer raw = compute::hostBuffer(vk, texels.data(), texels.size() * sizeof(float));
    temps.push_back(raw);
    const uint64_t count = uint64_t(w) * uint64_t(h);
    DecodePush push{raw.address,
                    dst,
                    uint32_t(w),
                    uint32_t(h),
                    kDecodeRgba32f,
                    0,
                    groupsX(count),
                    dstStride,
                    uint32_t(w),
                    uint32_t(h),
                    {1.0f, 1.0f},
                    {0.0f, 0.0f},
                    0,
                    0};
    VkPipelineLayout layout;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, kernel(vk, "tex_decode.spv", "texDecodeCS", sizeof(DecodePush), layout));
    vkCmdPushConstants(cmd, layout, kCompute, 0, sizeof(push), &push);
    dispatchLinear(cmd, count);
}

/** A slice of an evaluation nothing on screen waits for: short while a stroke paints, so its dabs don't queue behind it. */
double backgroundSliceMs() { return paint::strokeRecent() ? 3.0 : 40.0; }

/**
 * Runs a plan whose outputs don't fit one GPU buffer as virtual texture pages do: everything but the final output passes
 * at the plan's size, those page by page into host memory. Throws ArenaTooLarge when even that doesn't fit.
 */
void evaluatePaged(const Plan& part, const tex::EvalOptions& options, uint64_t maxArenaBytes, tex::EvalResult& result)
{
    LILA_ZONE();
    Renderer& r = Renderer::get();
    VulkanContext* vkc = r.context();
    if (!vkc)
        throw std::runtime_error("no GPU: the renderer isn't running");
    const uint64_t deviceLimit = vkc->properties.limits.maxStorageBufferRange;
    const uint64_t limit = maxArenaBytes ? std::min<uint64_t>(maxArenaBytes, deviceLimit) : deviceLimit;
    std::vector<std::string> names;
    for (const auto& [name, id] : part.outputs)
        names.push_back(name);
    // A batch holds a page per output and per External (with a border); keep it within half of what one buffer holds.
    size_t perPage = names.size();
    for (const BufferDesc& b : part.buffers)
        perPage += b.kind == BufferKind::External ? 1 : 0;
    int side = 1024;
    while (side > 16 && uint64_t(Evaluator::kPagesPerBatch) * uint64_t(side + 4) * uint64_t(side + 4) * kTexel * perPage > limit / 2)
        side /= 2;

    Inputs in;
    in.pages = true;
    in.pageSize = side;
    in.maxArenaBytes = maxArenaBytes;
    in.imageRoot = options.imageRoot;
    in.uvOffset[0] = options.uvOffset[0];
    in.uvOffset[1] = options.uvOffset[1];
    const std::set<std::string> whole = wholeExternals(part);
    for (const BufferDesc& b : part.buffers)
        if (b.kind == BufferKind::External && whole.contains(b.name))
            if (auto it = options.externals.find(b.name); it != options.externals.end())
                in.cpuExternals.emplace(b.name, it->second);
    Evaluator ev;
    if (std::string err = ev.setPlan(part, std::move(in)); !err.empty())
        throw std::runtime_error(err);
    r.runTask([&ev](VulkanContext& vk) { return ev.step(vk, backgroundSliceMs()) || ev.pagesReady(); }).get();

    const int W = part.width, H = part.height;
    std::vector<PageLayer> layers;
    for (const std::string& name : names)
        for (int c = 0; c < 4; ++c)
        {
            PageLayer l;
            l.channels[0] = {name, c, 0.0f};
            l.format = TextureFormat::R32F;
            layers.push_back(l);
        }
    std::vector<PageJob> jobs;
    for (int y = 0; y < H; y += side)
        for (int x = 0; x < W; x += side)
        {
            PageJob j;
            j.x0 = x;
            j.y0 = y;
            j.width = std::min(side, W - x);
            j.height = std::min(side, H - y);
            j.levelWidth = W;
            j.levelHeight = H;
            jobs.push_back(j);
        }
    for (const std::string& name : names)
        result.outputs[name] = image::Image{W, H, std::vector<float>(size_t(W) * size_t(H) * 4, 0.0f), {}};

    // Unpainted paint channels read as the CPU evaluator reads them: masks 1, the rest 0.
    static const image::Image kZero{1, 1, {0.0f, 0.0f, 0.0f, 0.0f}, {}}, kOne{1, 1, {1.0f, 1.0f, 1.0f, 1.0f}, {}};
    std::vector<compute::Buffer>* temps = nullptr;
    RegionSource load;
    load.load = [&](VulkanContext& vk, VkCommandBuffer cmd, const Region& r) {
        const std::string& name = r.name;
        const image::Image* img = nullptr;
        std::string channel;
        if (auto it = options.externals.find(name); it != options.externals.end() && it->second && it->second->width > 0)
            img = it->second.get();
        else if (tex::paint::parseExternalName(name, nullptr, &channel))
            img = channel == tex::paint::kMaskChannel ? &kOne : &kZero;
        recordCpuRegion(vk, cmd, img, options.uvOffset, r.levelWidth, r.levelHeight, r.rect, r.dst, r.stride, *temps);
        return true;
    };

    r.runTask([&](VulkanContext& vk) {
         const size_t L = layers.size();
         const VkDeviceSize pageBytes = VkDeviceSize(side) * VkDeviceSize(side) * sizeof(float);
         compute::Buffer out = compute::makeBuffer(vk, VkDeviceSize(Evaluator::kPagesPerBatch) * L * pageBytes, 0, compute::Host::Read);
         compute::Submitter sub;
         sub.init(vk);
         std::vector<compute::Buffer> batchTemps;
         temps = &batchTemps;
         auto cleanup = [&] {
             for (compute::Buffer& t : batchTemps)
                 compute::destroy(vk, t);
             batchTemps.clear();
         };
         try
         {
             for (size_t at = 0; at < jobs.size();)
             {
                 std::vector<PageJob> batch(jobs.begin() + std::ptrdiff_t(at),
                                            jobs.begin() + std::ptrdiff_t(std::min(jobs.size(), at + Evaluator::kPagesPerBatch)));
                 for (size_t j = 0; j < batch.size(); ++j)
                     for (size_t l = 0; l < L; ++l)
                         batch[j].layers.push_back(out.address + VkDeviceAddress((j * L + l) * pageBytes));
                 size_t n = 0;
                 sub.run(vk, [&](VkCommandBuffer cmd) { n = ev.recordPages(vk, cmd, batch, layers, load, batchTemps); });
                 cleanup();
                 if (n == 0)
                     throw std::runtime_error("texture graph pages: the plan made no pages");
                 compute::invalidate(vk, out);
                 const auto* texels = static_cast<const float*>(out.mapped);
                 for (size_t j = 0; j < n; ++j)
                 {
                     const PageJob& job = batch[j];
                     for (size_t l = 0; l < L; ++l)
                     {
                         image::Image& img = result.outputs[names[l / 4]];
                         const float* src = texels + (j * L + l) * size_t(side) * size_t(side);
                         for (int y = 0; y < job.height; ++y)
                             for (int x = 0; x < job.width; ++x)
                                 img.rgba[(size_t(job.y0 + y) * size_t(W) + size_t(job.x0 + x)) * 4 + l % 4] =
                                     src[size_t(y) * size_t(job.width) + size_t(x)];
                     }
                 }
                 at += n;
             }
         }
         catch (...)
         {
             cleanup();
             sub.destroy(vk);
             compute::destroy(vk, out);
             throw;
         }
         sub.destroy(vk);
         compute::destroy(vk, out);
         return true;
     }).get();

    const Stats s = ev.stats();
    result.compiled += s.compiled;
    result.cached += s.cached;
    for (const std::string& w : s.warnings)
        if (std::find(result.warnings.begin(), result.warnings.end(), w) == result.warnings.end())
            result.warnings.push_back(w);
}

/** Runs the plan for the named outputs into result, halving the group while its buffers don't fit one GPU buffer. */
void evaluateGroup(const Plan& plan, const tex::EvalOptions& options, std::span<const std::string> names, uint64_t maxArenaBytes, tex::EvalResult& result)
{
    LILA_ZONE();
    const Plan part = names.size() == plan.outputs.size() ? plan : outputsOnly(plan, names);
    Inputs in;
    auto external = [&](int b) {
        const BufferDesc& d = part.buffers[size_t(b)];
        if (d.kind == BufferKind::External && !in.cpuExternals.contains(d.name))
            if (auto it = options.externals.find(d.name); it != options.externals.end())
                in.cpuExternals.emplace(d.name, it->second);
    };
    for (const Pass& p : part.passes)
    {
        for (int b : p.reads)
            external(b);
        for (const auto& [id, b] : p.inputBuffers)
            external(b);
    }
    in.compact = true;
    in.maxArenaBytes = maxArenaBytes;
    in.imageRoot = options.imageRoot;
    in.uvOffset[0] = options.uvOffset[0];
    in.uvOffset[1] = options.uvOffset[1];
    Evaluator ev;
    if (std::string err = ev.setPlan(part, std::move(in)); !err.empty())
        throw std::runtime_error(err);
    try
    {
        Renderer::get().runTask([&ev](VulkanContext& vk) { return ev.step(vk, backgroundSliceMs()); }).get();
    }
    catch (const ArenaTooLarge&)
    {
        if (names.size() < 2)
        {
            try
            {
                evaluatePaged(part, options, maxArenaBytes, result);
                return;
            }
            catch (const ArenaTooLarge&)
            {
            }
            tex::EvalResult cpu = tex::evaluateCpu(part, options);
            result.outputs.merge(cpu.outputs);
            result.warnings.insert(result.warnings.end(), cpu.warnings.begin(), cpu.warnings.end());
            result.warnings.push_back("texture graph: " + names[0] + " at " + std::to_string(part.width) + " x " + std::to_string(part.height) +
                                      " needs more than the GPU can hold, so it was evaluated on the CPU (slower)");
            return;
        }
        const size_t half = names.size() / 2;
        evaluateGroup(plan, options, names.first(half), maxArenaBytes, result);
        evaluateGroup(plan, options, names.subspan(half), maxArenaBytes, result);
        return;
    }
    result.outputs.merge(ev.readOutputs());
    const Stats s = ev.stats();
    result.compiled += s.compiled;
    result.cached += s.cached;
    for (const std::string& w : s.warnings)
        if (std::find(result.warnings.begin(), result.warnings.end(), w) == result.warnings.end())
            result.warnings.push_back(w);
}
} // namespace

tex::EvalResult evaluate(const Plan& plan, const tex::EvalOptions& options, uint64_t maxArenaBytes)
{
    LILA_ZONE();
    if (!plan.error.empty())
        throw std::runtime_error(plan.error);
    Renderer& r = Renderer::get();
    if (!r.running() && !r.start())
        throw std::runtime_error("no GPU: the renderer could not start");
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::string> names;
    for (const auto& [name, id] : plan.outputs)
        names.push_back(name);
    tex::EvalResult result;
    evaluateGroup(plan, options, names, maxArenaBytes, result);
    result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return result;
}

PageSplit splitPages(const Plan& plan, bool atPlanSize)
{
    PageSplit out;
    out.pass.assign(plan.passes.size(), 0);
    out.external.assign(plan.buffers.size(), 0);
    out.margin.assign(plan.buffers.size(), 0);
    std::vector<std::vector<size_t>> readers(plan.buffers.size());
    for (size_t i = 0; i < plan.passes.size(); ++i)
    {
        for (int r : plan.passes[i].reads)
            readers[size_t(r)].push_back(i);
        for (const auto& [id, r] : plan.passes[i].inputBuffers)
            readers[size_t(r)].push_back(i);
    }
    // The margin a buffer needs for one reader, or -1 when that reader needs the whole buffer.
    auto marginFor = [&](int b, size_t reader) {
        const Pass& p = plan.passes[reader];
        if (!out.pass[reader])
            return -1;
        const int around = out.margin[size_t(p.output)];
        if (std::find(p.local.begin(), p.local.end(), b) != p.local.end())
            return around + int(kPageMargin);
        if (auto it = p.reach.find(b); atPlanSize && it != p.reach.end() && around + it->second <= kMaxPageMargin)
            return around + it->second + int(kPageMargin);
        return -1;
    };
    // Every reader of b in pages: the widest margin, else -1.
    auto pageMargin = [&](int b) {
        int margin = 0;
        for (size_t r : readers[size_t(b)])
        {
            const int m = marginFor(b, r);
            if (m < 0)
                return -1;
            margin = std::max(margin, m);
        }
        return margin;
    };
    // Passes run in order, so from the last one back every reader of an output is decided before its writer.
    for (size_t i = plan.passes.size(); i-- > 0;)
    {
        const Pass& p = plan.passes[i];
        const BufferDesc& b = plan.buffers[size_t(p.output)];
        if (p.kind != PassKind::Fused || (b.kind != BufferKind::Output && readers[size_t(p.output)].empty()))
            continue;
        // A node at a size of its own is resampled by what reads it: that needs its whole buffer.
        if (b.kind != BufferKind::Output && b.width > 0 && (b.width != plan.width || b.height != plan.height))
            continue;
        if (const int m = pageMargin(p.output); m >= 0)
        {
            out.pass[i] = 1;
            out.margin[size_t(p.output)] = m;
        }
    }
    for (const BufferDesc& b : plan.buffers)
        if (b.kind == BufferKind::External && !readers[size_t(b.id)].empty())
            if (const int m = pageMargin(b.id); m >= 0)
            {
                out.external[size_t(b.id)] = 1;
                out.margin[size_t(b.id)] = m;
            }
    return out;
}

std::set<std::string> wholeExternals(const Plan& plan, bool atPlanSize)
{
    const PageSplit split = splitPages(plan, atPlanSize);
    std::set<std::string> out;
    for (const Pass& p : plan.passes)
        for (int r : p.reads)
            if (plan.buffers[size_t(r)].kind == BufferKind::External && !split.external[size_t(r)])
                out.insert(plan.buffers[size_t(r)].name);
    return out;
}

void recordUvRegion(VulkanContext& vk, VkCommandBuffer cmd, const float uvOffset[2], const Region& region)
{
    const std::array<int, 4>& rect = region.rect;
    const int levelWidth = region.levelWidth, levelHeight = region.levelHeight;
    const uint32_t w = uint32_t(std::max(rect[2] - rect[0], 0)), h = uint32_t(std::max(rect[3] - rect[1], 0));
    VkPipelineLayout layout;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, kernel(vk, "tex_uvfill.spv", "texUvFillCS", sizeof(UvPush), layout));
    const float lw = float(std::max(levelWidth, 1)), lh = float(std::max(levelHeight, 1));
    const UvPush push{region.dst, w, h, uvOffset[0] + float(rect[0]) / lw, uvOffset[1] - float(rect[1]) / lh, region.half ? 1u : 0u, uint32_t(lw), uint32_t(lh), 0};
    vkCmdPushConstants(cmd, layout, kCompute, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
}

bool recordImageRegion(VulkanContext& vk, VkCommandBuffer cmd, const GpuImageRef& image, const Region& region, std::vector<compute::Buffer>& temps)
{
    const std::array<int, 4>& rect = region.rect;
    int levelWidth = region.levelWidth, levelHeight = region.levelHeight;
    const VkDeviceAddress dst = region.dst;
    const uint32_t dstStride = region.stride;
    const int w = rect[2] - rect[0], h = rect[3] - rect[1];
    if (!image || w <= 0 || h <= 0)
        return false;
    std::vector<compute::Buffer> staging;
    const bool ok = image->prepare(vk, cmd, staging);
    temps.insert(temps.end(), staging.begin(), staging.end());
    if (!ok || !image->realized())
        return false;
    levelWidth = std::max(levelWidth, 1);
    levelHeight = std::max(levelHeight, 1);
    // The part of the level the rectangle covers, in image texels; texels outside the level clamp to it.
    const std::array<int, 4> inside{std::clamp(rect[0], 0, levelWidth - 1), std::clamp(rect[1], 0, levelHeight - 1),
                                    std::clamp(rect[2], 1, levelWidth), std::clamp(rect[3], 1, levelHeight)};
    const std::array<int, 4> src = Rect::texels(inside, levelWidth, levelHeight).cover(image->width(), image->height());
    const int sw = std::max(src[2] - src[0], 1), sh = std::max(src[3] - src[1], 1);
    compute::Buffer raw =
        compute::makeBuffer(vk, (VkDeviceSize(sw) * VkDeviceSize(sh) * VkDeviceSize(texelBytes(image->format())) + 3) & ~VkDeviceSize(3), 0, compute::Host::None);
    temps.push_back(raw);
    image->recordReadRect(cmd, raw, 0, src[0], src[1], sw, sh);
    compute::memoryBarrier(cmd);
    const float sx = float(image->width()) / float(levelWidth), sy = float(image->height()) / float(levelHeight);
    const uint64_t texels = uint64_t(w) * uint64_t(h);
    DecodePush push{raw.address,
                    dst,
                    uint32_t(w),
                    uint32_t(h),
                    formatCode(image->format()),
                    usesSrgb(image->format(), image->desc().srgb) ? 1u : 0u,
                    groupsX(texels),
                    dstStride,
                    uint32_t(sw),
                    uint32_t(sh),
                    {sx, sy},
                    {float(rect[0]) * sx - float(src[0]), float(rect[1]) * sy - float(src[1])},
                    region.half ? 1u : 0u,
                    0};
    VkPipelineLayout layout;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, kernel(vk, "tex_decode.spv", "texDecodeCS", sizeof(DecodePush), layout));
    vkCmdPushConstants(cmd, layout, kCompute, 0, sizeof(push), &push);
    dispatchLinear(cmd, texels);
    return true;
}

std::pair<size_t, size_t> spirvCacheStats()
{
    Shared& s = shared();
    std::scoped_lock lock(s.mutex);
    return {s.compiles, s.hits};
}

void registerTexGpu()
{
    tex::setGpuEvaluator({[](const Plan& p, const tex::EvalOptions& o) { return evaluate(p, o); },
                          [] {
                              Renderer& r = Renderer::get();
                              return r.running() || r.start();
                          }});
}
} // namespace lila::render::texgpu
