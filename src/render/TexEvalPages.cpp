#include "render/TexEval.h"
#include "render/TexEvalInternal.h"

#include <bit>
#include <chrono>
#include <shared_mutex>

namespace lila::render::texgpu
{
namespace
{
// Vectors first: in push constants they align to 16 bytes.
struct ComposePush
{
    uint32_t srcSize[4];
    uint32_t srcMode[4];
    float constants[4];
    VkDeviceAddress dst;
    VkDeviceAddress src[4];
    uint32_t width, height, format, srgb, groupsX, words;
    float x0, y0, levelW, levelH;
};
static_assert(sizeof(ComposePush) == 128);
} // namespace

bool Evaluator::pagesReady() const
{
    const State& st = *m;
    std::scoped_lock lock(st.mutex);
    return st.cur && st.cur->inputs.pages && !st.pending && st.arena.buffer && !st.anyWork() && !st.arenaFresh && !st.sub.busy();
}

bool Evaluator::pagesUsable() const
{
    const State& st = *m;
    return pagesReady() || (st.cur && st.cur->inputs.pages && st.arena.buffer && st.wholeMade && !st.arenaFresh && !st.trimmed);
}

size_t Evaluator::pageBatch() const { return m->pageBatch; }

void Evaluator::forgetPage(uint32_t id)
{
    State::Kept& k = m->kept;
    if (auto it = k.slotOf.find(id); it != k.slotOf.end())
    {
        k.free.push_back(it->second);
        k.slotOf.erase(it);
    }
}

void Evaluator::forgetPages()
{
    State::Kept& k = m->kept;
    k.slotOf.clear();
    k.free.clear();
    for (uint32_t s = uint32_t(k.used.size()); s-- > 0;)
        k.free.push_back(s);
}

std::vector<uint8_t> Evaluator::layersReached(std::span<const PageLayer> layers, const std::set<std::string>& changing) const
{
    std::vector<uint8_t> out(layers.size(), 1);
    const State& st = *m;
    if (!st.cur)
        return out;
    const Plan& plan = st.cur->plan;
    std::vector<uint8_t> reached(plan.buffers.size(), 0);
    for (const BufferDesc& b : plan.buffers)
        reached[size_t(b.id)] = b.kind == BufferKind::External && changing.contains(b.name);
    for (const Pass& p : plan.passes)
        if (std::ranges::any_of(p.reads, [&](int r) { return reached[size_t(r)] != 0; }))
            reached[size_t(p.output)] = 1;
    for (size_t l = 0; l < layers.size(); ++l)
        out[l] = std::ranges::any_of(layers[l].channels, [&](const StoreTarget::Source& s) {
            auto it = s.output.empty() ? plan.outputs.end() : plan.outputs.find(s.output);
            return it != plan.outputs.end() && reached[size_t(it->second)];
        });
    return out;
}

/** Works out which page passes a change reaches, and which buffers of the others each page keeps for them. */
void Evaluator::State::planKept(const std::set<std::string>& changing, std::span<const PageLayer> layers)
{
    std::vector<std::string> outputs;
    for (const PageLayer& l : layers)
        for (const StoreTarget::Source& c : l.channels)
            if (!c.output.empty())
                outputs.push_back(c.output);
    if (kept.ready && kept.changing == changing && kept.outputs == outputs)
        return;
    const VkDeviceSize base = kept.base, area = kept.area;
    kept = {};
    kept.base = base;
    kept.area = area;
    kept.changing = changing;
    kept.outputs = std::move(outputs);
    const Prepared& c = *cur;
    const Plan& plan = c.plan;
    const size_t nb = plan.buffers.size(), np = plan.passes.size();
    std::vector<uint8_t> changes(nb, 0), wanted(nb, 0);
    for (const BufferDesc& b : plan.buffers)
        changes[size_t(b.id)] = b.kind == BufferKind::External && changing.contains(b.name);
    kept.reached.assign(np, 0);
    kept.under.assign(np, 0);
    for (size_t p = 0; p < np; ++p)
        if (c.pagePass[p] && std::ranges::any_of(plan.passes[p].reads, [&](int r) { return changes[size_t(r)] != 0; }))
        {
            kept.reached[p] = 1;
            changes[size_t(plan.passes[p].output)] = 1;
        }
    // Kept: page buffers the change leaves alone that a reached pass reads or a layer takes.
    auto keep = [&](int b) {
        const size_t id = size_t(b);
        // Externals load again each time: no dearer than reading them back.
        if (!changes[id] && pageOutputAt.contains(b))
        {
            kept.place.emplace(b, 0);
            wanted[id] = 1;
        }
    };
    for (size_t p = 0; p < np; ++p)
        if (kept.reached[p])
            for (int r : plan.passes[p].reads)
                keep(r);
    for (const std::string& name : kept.outputs)
        if (auto it = plan.outputs.find(name); it != plan.outputs.end())
            keep(it->second);
    for (size_t p = np; p-- > 0;)
        if (c.pagePass[p] && !kept.reached[p] && wanted[size_t(plan.passes[p].output)])
        {
            kept.under[p] = 1;
            for (int r : plan.passes[p].reads)
                wanted[size_t(r)] = 1;
        }
    const VkDeviceSize page = VkDeviceSize(std::max(c.inputs.pageSize, 8));
    for (auto& [b, at] : kept.place)
    {
        at = kept.slotTexels;
        const VkDeviceSize side = page + 2 * VkDeviceSize(c.pageMargin[size_t(b)]);
        kept.slotTexels += ((c.pageHalf[size_t(b)] ? (side * side + 1) / 2 : side * side) + 15) & ~VkDeviceSize(15);
    }
    kept.ready = true;
}

/** Makes the arena longer by the area pages are kept in, carrying over what it holds. False when there is no room. */
bool Evaluator::State::growKept(VulkanContext& vk, VkCommandBuffer cmd, std::vector<compute::Buffer>& temps)
{
    if (kept.area)
        return true;
    if (keptRefused)
        return false;
    const VkDeviceSize want = VkDeviceSize(cur->inputs.keptBytes) / kTexel;
    const VkDeviceSize room = arenaLimit / kTexel > arenaTexels ? arenaLimit / kTexel - arenaTexels : 0;
    const VkDeviceSize area = std::min(want, room) & ~VkDeviceSize(15);
    if (area == 0)
        return false;
    if (!keptArena.valid())
    {
        keptArenaTexels = arenaTexels + area;
        keptArena = std::async(std::launch::async, [&vk, bytes = keptArenaTexels * kTexel]() -> compute::Buffer {
            std::shared_lock deviceUse(compute::offThreadDeviceUse());
            try
            {
                return Renderer::get().context() ? compute::makeBuffer(vk, bytes, 0, compute::Host::None) : compute::Buffer{};
            }
            catch (const std::exception&)
            {
                return {};
            }
        });
        return false;
    }
    if (keptArena.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return false;
    compute::Buffer bigger = keptArena.get();
    if (!bigger.buffer)
    {
        keptRefused = true;
        return false;
    }
    if (keptArenaTexels != arenaTexels + area)
    {
        // A plan since then needs another size: the next call asks again.
        compute::destroy(vk, bigger);
        return false;
    }
    compute::memoryBarrier(cmd);
    const VkBufferCopy all{0, 0, arenaTexels * kTexel};
    vkCmdCopyBuffer(cmd, arena.buffer, bigger.buffer, 1, &all);
    compute::memoryBarrier(cmd);
    temps.push_back(arena);
    arena = bigger;
    kept.base = arenaTexels;
    kept.area = area;
    arenaTexels += area;
    return true;
}

size_t Evaluator::recordPages(VulkanContext& vk, VkCommandBuffer cmd, std::span<const PageJob> jobs, std::span<const PageLayer> layers,
                              const RegionSource& source, std::vector<compute::Buffer>& temps, int ring, const std::set<std::string>* changing)
{
    LILA_ZONE();
    State& st = *m;
    if (jobs.empty() || !pagesUsable())
        return 0;
    const Prepared& c = *st.cur;
    const Plan& plan = c.plan;
    const size_t n = std::min(jobs.size(), st.pageBatch);
    State::PageRing& host = st.pageRings.at(size_t(ring));
    const int side = std::max(c.inputs.pageSize, 8);
    for (size_t j = 0; j < n; ++j)
        if (jobs[j].width > side || jobs[j].height > side || jobs[j].width < 1 || jobs[j].height < 1 || jobs[j].layers.size() != layers.size())
            throw std::runtime_error("texture graph pages: a page doesn't fit the plan's page size or layers");

    // Every layer channel's source: a page pass's output (per page) or a buffer the base passes made (sampled whole).
    struct Source
    {
        int buffer = -1;
        bool page = false;
    };
    std::vector<std::array<Source, 4>> sources(layers.size());
    for (size_t l = 0; l < layers.size(); ++l)
        for (size_t ch = 0; ch < 4; ++ch)
        {
            const std::string& name = layers[l].channels[ch].output;
            if (name.empty())
                continue;
            auto it = plan.outputs.find(name);
            if (it == plan.outputs.end())
                throw std::runtime_error("the plan has no output " + name);
            sources[l][ch] = {it->second, st.pageOutputAt.contains(it->second)};
        }

    ensurePassLayout(vk);
    if (!host.pool)
    {
        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kMaxDispatches}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * kMaxDispatches}};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = kMaxDispatches;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(vk.device, &ci, nullptr, &host.pool) != VK_SUCCESS)
            throw std::runtime_error("texture graph GPU: cannot create a descriptor pool");
    }
    vkResetDescriptorPool(vk.device, host.pool, 0);
    if (!host.headers.buffer)
        host.headers = compute::makeBuffer(vk, kHeaderStride * kMaxDispatches, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, compute::Host::Write);

    // With changing, a page that has a slot runs only what the change reaches; one that gets its slot now makes what
    // the slot keeps as well. A page without one (no room) does that every time.
    constexpr uint32_t kNoSlot = 0xFFFFFFFFu;
    std::vector<uint32_t> slot(n, kNoSlot);
    std::vector<uint8_t> cached(n, 0);
    if (changing)
    {
        st.planKept(*changing, layers);
        State::Kept& k = st.kept;
        if (k.slotTexels && st.growKept(vk, cmd, temps) && k.used.empty() && k.area >= k.slotTexels)
        {
            k.used.assign(size_t(k.area / k.slotTexels), 0);
            k.pageOf.assign(k.used.size(), 0);
            forgetPages();
        }
        ++k.clock;
        for (size_t j = 0; j < n; ++j)
        {
            if (k.slotTexels == 0)
            {
                cached[j] = 1;
                continue;
            }
            auto it = k.slotOf.find(jobs[j].id);
            cached[j] = it != k.slotOf.end();
            if (!cached[j])
            {
                if (k.free.empty())
                {
                    // The page painted longest ago gives its slot up; one from this call can't.
                    const auto oldest = std::min_element(k.used.begin(), k.used.end());
                    if (oldest == k.used.end() || *oldest == k.clock)
                        continue;
                    const uint32_t s = uint32_t(oldest - k.used.begin());
                    k.slotOf.erase(k.pageOf[s]);
                    k.free.push_back(s);
                }
                it = k.slotOf.emplace(jobs[j].id, k.free.back()).first;
                k.free.pop_back();
            }
            slot[j] = it->second;
            k.used[slot[j]] = k.clock;
            k.pageOf[slot[j]] = jobs[j].id;
        }
    }
    auto runs = [&](size_t pass, size_t job) { return !changing || st.kept.reached[pass] || (!cached[job] && st.kept.under[pass]); };

    // Where a page keeps each buffer, in texels: its slot, else its own piece of the page area.
    auto placeOf = [&](size_t job, int b) {
        if (slot[job] != kNoSlot)
            if (auto it = st.kept.place.find(b); it != st.kept.place.end())
                return st.kept.base + VkDeviceSize(slot[job]) * st.kept.slotTexels + it->second;
        return st.pageBase + VkDeviceSize(job) * st.pageTexels + (c.regionExternal[size_t(b)] ? st.pageExternalAt.at(b) : st.pageOutputAt.at(b));
    };

    // Per page uniforms: the plan's, with the descriptors of what the page passes read in pages pointing at the page's
    // regions, each placed by a slot appended after the plan's.
    std::vector<int> regions;
    for (const BufferDesc& b : plan.buffers)
        if (c.regionExternal[size_t(b.id)] || st.pageOutputAt.contains(b.id))
            regions.push_back(b.id);
    const VkDeviceSize align = std::max<VkDeviceSize>(vk.properties.limits.minStorageBufferOffsetAlignment, 16);
    const VkDeviceSize uniformBytes = (st.uniformValues.size() + regions.size() * 4) * sizeof(float);
    const VkDeviceSize uniformStride = (uniformBytes + align - 1) / align * align;
    if (host.uniforms.size < uniformStride * n)
    {
        compute::destroy(vk, host.uniforms);
        host.uniforms = compute::makeBuffer(vk, uniformStride * st.pageBatch, 0, compute::Host::Write);
    }
    auto regionOf = [&](size_t job, int b) {
        const PageJob& j = jobs[job];
        const int margin = c.pageMargin[size_t(b)];
        Region r{plan.buffers[size_t(b)].name, j.levelWidth, j.levelHeight, {j.x0 - margin, j.y0 - margin, j.x0 + j.width + margin, j.y0 + j.height + margin}};
        r.stride = uint32_t(j.width + 2 * margin);
        r.half = c.pageHalf[size_t(b)] != 0;
        return r;
    };
    const int slots = int(st.uniformValues.size() / 4);
    std::vector<float> u = st.uniformValues;
    u.resize(u.size() + regions.size() * 4, 0.0f);
    /** External regions each page loads right before the pass that first reads them. */
    std::vector<std::vector<int>> loads(n);
    for (size_t j = 0; j < n; ++j)
    {
        const PageJob& job = jobs[j];
        for (size_t k = 0; k < regions.size(); ++k)
        {
            const int b = regions[k];
            const size_t id = size_t(b);
            const int margin = c.pageMargin[id];
            const uint32_t place = uint32_t(slots + int(k)) << 8;
            uint32_t d[4] = {uint32_t(placeOf(j, b) * 2), uint32_t(job.width + 2 * margin), uint32_t(job.height + 2 * margin),
                             2u | (c.pageHalf[id] ? 1u : 0u) | place};
            if (c.regionExternal[id])
            {
                const RegionFill fill = source.fill ? source.fill(regionOf(j, b)) : RegionFill::Texels;
                if (fill == RegionFill::Texels)
                    loads[j].push_back(b);
                else
                {
                    // One texel every read clamps to.
                    d[0] = uint32_t((st.constBase + (fill == RegionFill::One ? 16 : 0)) * 2);
                    d[1] = d[2] = 1;
                    d[3] = 2u | place;
                }
            }
            std::memcpy(&u[size_t(plan.buffers[id].slot) * 4], d, sizeof(d));
            // The region's first texel in the tile's uv space as texReadBuf sees it (UDIM offset included).
            float* t = &u[size_t(slots + int(k)) * 4];
            t[0] = float(double(c.inputs.uvOffset[0]) * job.levelWidth + job.x0 - margin);
            t[1] = float(-double(c.inputs.uvOffset[1]) * job.levelHeight + job.y0 - margin);
            t[2] = float(job.levelWidth);
            t[3] = float(job.levelHeight);
        }
        std::memcpy(static_cast<uint8_t*>(host.uniforms.mapped) + uniformStride * j, u.data(), u.size() * sizeof(float));
    }
    vmaFlushAllocation(vk.allocator, host.uniforms.alloc, 0, VK_WHOLE_SIZE);

    vkCmdFillBuffer(cmd, st.arena.buffer, st.constBase * kTexel, 16 * kTexel, 0);
    vkCmdFillBuffer(cmd, st.arena.buffer, (st.constBase + 16) * kTexel, 16 * kTexel, std::bit_cast<uint32_t>(1.0f));
    const uint64_t passKey = compute::layoutKey(0, kCompute, "texgraph");
    uint32_t dispatches = 0;
    for (size_t p = 0; p < plan.passes.size(); ++p)
    {
        if (!c.pagePass[p])
            continue;
        const Pass& pass = plan.passes[p];
        bool any = false;
        for (size_t j = 0; j < n && !any; ++j)
            any = runs(p, j);
        if (!any)
            continue;
        // What it reads was written by the passes before it, and its output and loads may take the place of something they read.
        compute::memoryBarrier(cmd);
        bool loaded = false;
        for (size_t j = 0; j < n; ++j)
        {
            if (!runs(p, j))
                continue;
            for (int r : pass.reads)
            {
                auto it = std::ranges::find(loads[j], r);
                if (it == loads[j].end())
                    continue;
                loads[j].erase(it);
                Region region = regionOf(j, r);
                const VkDeviceSize at = placeOf(j, r) * kTexel;
                region.dst = st.arena.address + at;
                const VkDeviceSize texels = VkDeviceSize(region.stride) * VkDeviceSize(region.rect[3] - region.rect[1]);
                if (!source.load || !source.load(vk, cmd, region))
                    vkCmdFillBuffer(cmd, st.arena.buffer, at, texels * (region.half ? kTexel / 2 : kTexel), 0);
                st.sliceLoaded += texels;
                loaded = true;
            }
        }
        if (loaded)
            compute::memoryBarrier(cmd);
        VkPipeline pipe = compute::sharedPipelines().get(vk, shared().passLayout, passKey, *c.code[p], c.codeHash[p], pass.entry.c_str());
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        const int margin = c.pageMargin[size_t(pass.output)];
        const bool half = c.pageHalf[size_t(pass.output)] != 0;
        for (size_t j = 0; j < n; ++j)
        {
            if (!runs(p, j))
                continue;
            const PageJob& job = jobs[j];
            const int x0 = job.x0 - margin, y0 = job.y0 - margin, w = job.width + 2 * margin, h = job.height + 2 * margin;
            const double lw = double(job.levelWidth), lh = double(job.levelHeight);
            PassHeader header{{float(w), float(h), 1.0f / float(w), 1.0f / float(h)},
                              {float(double(c.inputs.uvOffset[0]) + double(x0) / lw), float(double(c.inputs.uvOffset[1]) + 1.0 - double(y0 + h) / lh),
                               float(double(w) / lw), float(double(h) / lh)},
                              {half ? 1u : 0u, 0u, 0u, 0u}};
            std::memcpy(static_cast<uint8_t*>(host.headers.mapped) + dispatches * kHeaderStride, &header, sizeof(header));
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = host.pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &shared().setLayout;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (vkAllocateDescriptorSets(vk.device, &ai, &set) != VK_SUCCESS)
                throw std::runtime_error("texture graph GPU: out of descriptor sets");
            const VkDescriptorBufferInfo infos[4] = {
                {host.headers.buffer, dispatches * kHeaderStride, sizeof(PassHeader)},
                {host.uniforms.buffer, uniformStride * j, uniformBytes},
                {st.arena.buffer, 0, VK_WHOLE_SIZE},
                {st.arena.buffer, placeOf(j, pass.output) * kTexel, VkDeviceSize(w) * VkDeviceSize(h) * (half ? kTexel / 2 : kTexel)}};
            VkWriteDescriptorSet writes[4]{};
            for (uint32_t i = 0; i < 4; ++i)
            {
                writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[i].dstSet = set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[i].pBufferInfo = &infos[i];
            }
            vkUpdateDescriptorSets(vk.device, 4, writes, 0, nullptr);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, shared().passLayout, 0, 1, &set, 0, nullptr);
            vkCmdDispatch(cmd, uint32_t((w + 7) / 8), uint32_t((h + 7) / 8), 1);
            ++dispatches;
            st.sliceComputed += uint64_t(w) * uint64_t(h);
        }
    }
    if (dispatches)
        vmaFlushAllocation(vk.allocator, host.headers.alloc, 0, VK_WHOLE_SIZE);
    compute::memoryBarrier(cmd);

    VkPipelineLayout layout;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, kernel(vk, "tex_page.spv", "texComposeCS", sizeof(ComposePush), layout));
    for (size_t j = 0; j < n; ++j)
    {
        const PageJob& job = jobs[j];
        for (size_t l = 0; l < layers.size(); ++l)
        {
            ComposePush push{};
            push.dst = job.layers[l];
            for (size_t ch = 0; ch < 4; ++ch)
            {
                const Source& src = sources[l][ch];
                push.constants[ch] = layers[l].channels[ch].constant;
                if (src.buffer < 0)
                    continue;
                const uint32_t comp = uint32_t(std::clamp(layers[l].channels[ch].component, 0, 3));
                if (src.page)
                {
                    // The page's texels inside the region, which has the output's margin around them.
                    const int margin = c.pageMargin[size_t(src.buffer)];
                    const bool half = c.pageHalf[size_t(src.buffer)] != 0;
                    const uint32_t stride = uint32_t(job.width + 2 * margin);
                    push.src[ch] = st.arena.address + placeOf(j, src.buffer) * kTexel +
                                   (VkDeviceSize(margin) * stride + VkDeviceSize(margin)) * (half ? kTexel / 2 : kTexel);
                    push.srcSize[ch] = stride | (uint32_t(job.height) << 16);
                    push.srcMode[ch] = comp | (half ? 0x100u : 0u);
                }
                else
                {
                    const auto [bw, bh] = c.sizes[size_t(src.buffer)];
                    push.src[ch] = st.arena.address + st.offset[size_t(src.buffer)] * kTexel;
                    push.srcSize[ch] = uint32_t(bw) | (uint32_t(bh) << 16);
                    push.srcMode[ch] = comp | 0x200u | (c.half[size_t(src.buffer)] ? 0x100u : 0u);
                }
            }
            const uint64_t texels = uint64_t(job.width) * uint64_t(job.height);
            const uint64_t words = (texels * uint64_t(texelBytes(layers[l].format)) + 3) / 4;
            push.width = uint32_t(job.width);
            push.height = uint32_t(job.height);
            push.format = formatCode(layers[l].format);
            push.srgb = usesSrgb(layers[l].format, layers[l].srgb) ? 1u : 0u;
            push.groupsX = groupsX(words);
            push.words = uint32_t(words);
            push.x0 = float(job.x0);
            push.y0 = float(job.y0);
            push.levelW = float(job.levelWidth);
            push.levelH = float(job.levelHeight);
            vkCmdPushConstants(cmd, layout, kCompute, 0, sizeof(push), &push);
            dispatchLinear(cmd, words);
            st.sliceStored += texels;
        }
    }
    compute::memoryBarrier(cmd);
    {
        std::scoped_lock lock(st.mutex);
        st.stats.texelsLoaded += st.sliceLoaded;
        st.stats.texelsComputed += st.sliceComputed;
        st.stats.texelsStored += st.sliceStored;
    }
    st.sliceLoaded = st.sliceComputed = st.sliceStored = 0;
    return n;
}
} // namespace lila::render::texgpu
