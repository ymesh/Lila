#include "render/TexImagePages.h"

#include "core/Profile.h"
#include "render/GpuImage.h"
#include "render/GpuProfile.h"
#include "render/Renderer.h"
#include "render/TexEvalInternal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

namespace lila::render::texgpu
{
namespace
{
/** recordPages rings: a step's submission and a recordNow one can wait on the GPU together. */
constexpr int kStepRings = 4;
constexpr int kLiveRings = Evaluator::kPageRings - kStepRings;
/** The coarse level's longest side. */
constexpr int kCoarseSide = 512;
/** GPU time a live stroke's submission gives its pages, ms; those that don't fit follow in the next ones. */
constexpr double kLiveBudgetMs = 9.0;

constexpr uint8_t kCurrent = 0, kBehind = 1, kStale = 2;

VkDeviceSize pageLayerBytes(const GpuImage& img, int w, int h)
{
    return (VkDeviceSize(w) * VkDeviceSize(h) * VkDeviceSize(texelBytes(img.format())) + 255) & ~VkDeviceSize(255);
}

/** Pages as rectangles of grid cells {x0, y0, x1, y1}: runs along the rows, stacked where rows repeat them. */
std::vector<std::array<int, 4>> cellRects(std::span<const uint32_t> pages, int pagesX)
{
    std::vector<uint32_t> sorted(pages.begin(), pages.end());
    std::sort(sorted.begin(), sorted.end());
    std::vector<std::array<int, 4>> out;
    for (size_t i = 0; i < sorted.size();)
    {
        const int y = int(sorted[i]) / pagesX, x0 = int(sorted[i]) % pagesX;
        int x1 = x0 + 1;
        for (++i; i < sorted.size() && int(sorted[i]) == y * pagesX + x1 && x1 < pagesX; ++i)
            ++x1;
        auto above = std::ranges::find_if(out, [&](const std::array<int, 4>& r) { return r[0] == x0 && r[2] == x1 && r[3] == y; });
        if (above != out.end())
            (*above)[3] = y + 1;
        else
            out.push_back({x0, y, x1, y + 1});
    }
    return out;
}
} // namespace

struct ImagePages::Impl
{
    int width = 0, height = 0, pagesX = 0, pagesY = 0;
    Evaluator ev;

    mutable std::mutex mutex;
    // Guarded.
    std::vector<StoreTarget> stores;
    LoaderSource loader;
    /** kCurrent, kBehind (a live stroke changed its channels since, nothing else did) or kStale per page. */
    std::vector<uint8_t> stale;
    size_t staleCount = 0;
    /** Pages the stroke has touched: made first when everything is stale. Cleared once nothing is. */
    std::set<uint32_t> hot;
    /** What recordNow last said changes: what the pages behind are behind on. */
    std::set<std::string> liveChannels;
    /** Pages whose kept stroke state (Evaluator::recordPages changing) is out of date, or all of them. */
    std::set<uint32_t> forget;
    bool forgetAll = false;
    bool coarse = false;
    bool wholeReads = false, wholeChanged = false;
    PageStats counts;

    /** Sets a page's state. Lock held. */
    void mark(uint32_t page, uint8_t state)
    {
        uint8_t& s = stale.at(page);
        if ((s != kCurrent) != (state != kCurrent))
            staleCount += state != kCurrent ? size_t(1) : size_t(-1);
        s = state;
    }

    /** When recordNow last ran: a stroke's use, which the steps don't see. Render thread. */
    std::chrono::steady_clock::time_point lastLive{};
    std::atomic<bool> storedNow{false};
    /** A step has taken pages and its submission hasn't been seen to finish. */
    std::atomic<bool> inFlight{false};

    // Render thread.
    compute::Submitter sub;
    bool subReady = false;
    compute::Buffer staging, liveStaging;
    std::vector<compute::Buffer> temps;
    size_t slicePages = 0;
    std::atomic<int> recoveries{0};
    /** A guess high enough for a slow GPU until the first slice has been measured. */
    double msPerPage = 6.0;
    /** The same for recordNow's pages (guarded), and how many its last call made. */
    double msPerLivePage = 1.0;
    size_t livePages = 0;
    uint32_t cursor = 0;

    /** Leaves the images a change to those Externals can reach. Render thread. */
    void keepReached(std::vector<StoreTarget>& targets, const std::set<std::string>& changing) const
    {
        const std::vector<uint8_t> reached = ev.layersReached(layersOf(targets), changing);
        size_t k = 0;
        std::erase_if(targets, [&](const StoreTarget&) { return !reached[k++]; });
    }

    /** Drops what the evaluator kept of pages that changed under it. Render thread, lock held. */
    void applyForgets()
    {
        if (std::exchange(forgetAll, false))
            ev.forgetPages();
        for (uint32_t p : std::exchange(forget, {}))
            ev.forgetPage(p);
    }

    void markAll()
    {
        std::ranges::fill(stale, kStale);
        staleCount = stale.size();
        forget.clear();
        forgetAll = true;
    }

    /** The plan's images and what each is composed from, in page layer form. */
    static std::vector<PageLayer> layersOf(const std::vector<StoreTarget>& targets)
    {
        std::vector<PageLayer> out;
        for (const StoreTarget& t : targets)
        {
            PageLayer l;
            l.channels = t.channels;
            l.format = t.image->format();
            l.srgb = t.image->desc().srgb;
            out.push_back(l);
        }
        return out;
    }

    /** Records jobs at level width x height into a buffer, batch by batch, handing each batch's texels to copy before the next. */
    size_t recordJobs(VulkanContext& vk, VkCommandBuffer cmd, std::vector<PageJob> jobs, const std::vector<StoreTarget>& targets, const RegionSource& load,
                      compute::Buffer& buffer, std::vector<compute::Buffer>& out, int firstRing, int rings, const std::set<std::string>* changing,
                      const std::function<void(std::span<const PageJob>, std::span<const VkDeviceSize>)>& copy)
    {
        const std::vector<PageLayer> layers = layersOf(targets);
        const size_t batch = ev.pageBatch();
        VkDeviceSize perPage = 0;
        for (const StoreTarget& t : targets)
            perPage += pageLayerBytes(*t.image, kImagePage, kImagePage);
        if (buffer.size < perPage * batch)
        {
            // What still reads the old one was submitted before this: it goes with this submission's temporaries.
            if (buffer.buffer)
                out.push_back(buffer);
            buffer = compute::makeBuffer(vk, perPage * batch, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, compute::Host::None);
        }
        size_t done = 0;
        for (int ring = 0; ring < rings && done < jobs.size(); ++ring)
        {
            const std::span<PageJob> part(jobs.data() + done, std::min(batch, jobs.size() - done));
            std::vector<VkDeviceSize> offsets;
            VkDeviceSize at = 0;
            for (PageJob& j : part)
                for (const StoreTarget& t : targets)
                {
                    j.layers.push_back(buffer.address + at);
                    offsets.push_back(at);
                    at += pageLayerBytes(*t.image, j.width, j.height);
                }
            compute::memoryBarrier(cmd);
            const size_t n = ev.recordPages(vk, cmd, part, layers, load, out, firstRing + ring, changing);
            if (n == 0)
                break;
            compute::memoryBarrier(cmd);
            copy(part.first(n), std::span(offsets).first(n * targets.size()));
            done += n;
        }
        return done;
    }

    /** Evaluates pages of the full size into the images. Returns how many of them, from the first. */
    size_t recordFull(VulkanContext& vk, VkCommandBuffer cmd, std::span<const uint32_t> pages, const std::vector<StoreTarget>& targets, const RegionSource& load,
                      compute::Buffer& buffer, std::vector<compute::Buffer>& out, int firstRing, int rings,
                      const std::set<std::string>* changing = nullptr)
    {
        std::vector<PageJob> jobs;
        for (uint32_t p : pages)
        {
            PageJob j;
            j.x0 = int(p) % pagesX * kImagePage;
            j.y0 = int(p) / pagesX * kImagePage;
            j.width = std::min(kImagePage, width - j.x0);
            j.height = std::min(kImagePage, height - j.y0);
            j.levelWidth = width;
            j.levelHeight = height;
            j.id = p;
            jobs.push_back(std::move(j));
        }
        bool opened = false;
        gpuProfile::Sections gpuPass(cmd);
        LILA_GPU_SECTION(gpuPass, "Texture pages");
        const size_t L = targets.size();
        const size_t done = recordJobs(vk, cmd, std::move(jobs), targets, load, buffer, out, firstRing, rings, changing,
                                       [&](std::span<const PageJob> made, std::span<const VkDeviceSize> offsets) {
                                           if (!opened)
                                               for (const StoreTarget& t : targets)
                                                   t.image->beginWrite(cmd);
                                           opened = true;
                                           for (size_t l = 0; l < L; ++l)
                                           {
                                               std::vector<VkBufferImageCopy> regions;
                                               for (size_t j = 0; j < made.size(); ++j)
                                               {
                                                   VkBufferImageCopy r{};
                                                   r.bufferOffset = offsets[j * L + l];
                                                   r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                                                   r.imageOffset = {made[j].x0, made[j].y0, 0};
                                                   r.imageExtent = {uint32_t(made[j].width), uint32_t(made[j].height), 1};
                                                   regions.push_back(r);
                                               }
                                               vkCmdCopyBufferToImage(cmd, buffer.buffer, targets[l].image->image(), VK_IMAGE_LAYOUT_GENERAL, uint32_t(regions.size()),
                                                                      regions.data());
                                           }
                                       });
        if (!opened)
            return 0;
        std::vector<std::array<int, 4>> rects = cellRects(pages.first(done), pagesX);
        std::array<int, 4> box{width, height, 0, 0};
        for (std::array<int, 4>& r : rects)
        {
            r = {r[0] * kImagePage, r[1] * kImagePage, std::min(r[2] * kImagePage, width), std::min(r[3] * kImagePage, height)};
            box = {std::min(box[0], r[0]), std::min(box[1], r[1]), std::max(box[2], r[2]), std::max(box[3], r[3])};
        }
        LILA_GPU_SECTION(gpuPass, "Texture page mips");
        compute::memoryBarrier(cmd);
        for (const StoreTarget& t : targets)
        {
            t.image->noteWriteRegions(rects);
            t.image->noteWriteRect(box[0], box[1], box[2], box[3]);
            t.image->endWrite(cmd);
        }
        return done;
    }

    /** Evaluates the whole texture at a coarse mip level and fills the images from it. */
    bool recordCoarse(VulkanContext& vk, VkCommandBuffer cmd, const std::vector<StoreTarget>& targets, const RegionSource& load)
    {
        int level = 0;
        while ((std::max(width, height) >> level) > kCoarseSide && level + 1 < targets.front().image->levels())
            ++level;
        const auto [lw, lh] = targets.front().image->levelSize(level);
        std::vector<PageJob> jobs;
        for (int y = 0; y < lh; y += kImagePage)
            for (int x = 0; x < lw; x += kImagePage)
            {
                PageJob j;
                j.x0 = x;
                j.y0 = y;
                j.width = std::min(kImagePage, lw - x);
                j.height = std::min(kImagePage, lh - y);
                j.levelWidth = lw;
                j.levelHeight = lh;
                jobs.push_back(std::move(j));
            }
        const size_t L = targets.size(), count = jobs.size();
        // The pages laid out as whole levels, one per image.
        std::vector<VkDeviceSize> levelAt;
        VkDeviceSize bytes = 0;
        for (const StoreTarget& t : targets)
        {
            levelAt.push_back(bytes);
            bytes += pageLayerBytes(*t.image, lw, lh);
        }
        compute::Buffer whole = compute::makeBuffer(vk, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, compute::Host::None);
        temps.push_back(whole);
        const size_t done = recordJobs(vk, cmd, std::move(jobs), targets, load, staging, temps, 0, kStepRings, nullptr,
                                       [&](std::span<const PageJob> made, std::span<const VkDeviceSize> offsets) {
                                           std::vector<VkBufferCopy> rows;
                                           for (size_t j = 0; j < made.size(); ++j)
                                               for (size_t l = 0; l < L; ++l)
                                               {
                                                   const VkDeviceSize texel = VkDeviceSize(texelBytes(targets[l].image->format()));
                                                   for (int y = 0; y < made[j].height; ++y)
                                                       rows.push_back({offsets[j * L + l] + VkDeviceSize(y) * VkDeviceSize(made[j].width) * texel,
                                                                       levelAt[l] + (VkDeviceSize(made[j].y0 + y) * VkDeviceSize(lw) + VkDeviceSize(made[j].x0)) * texel,
                                                                       VkDeviceSize(made[j].width) * texel});
                                               }
                                           vkCmdCopyBuffer(cmd, staging.buffer, whole.buffer, uint32_t(rows.size()), rows.data());
                                       });
        if (done < count)
            return false;
        compute::memoryBarrier(cmd);
        for (size_t l = 0; l < L; ++l)
            targets[l].image->recordFromLevel(cmd, level, whole.buffer, levelAt[l]);
        return true;
    }

    bool prepareImages(VulkanContext& vk, VkCommandBuffer cmd, const std::vector<StoreTarget>& targets, std::vector<compute::Buffer>& out)
    {
        for (const StoreTarget& t : targets)
        {
            std::vector<compute::Buffer> s;
            const bool ok = t.image->prepare(vk, cmd, s);
            out.insert(out.end(), s.begin(), s.end());
            if (!ok)
                return false;
        }
        return true;
    }

    void freeTemps(VulkanContext& vk)
    {
        for (compute::Buffer& b : temps)
            compute::destroy(vk, b);
        temps.clear();
    }

    void release(VulkanContext& vk)
    {
        if (subReady)
            sub.waitLaunched(vk);
        freeTemps(vk);
        compute::destroy(vk, staging);
        compute::destroy(vk, liveStaging);
        if (subReady)
            sub.destroy(vk);
        subReady = false;
        inFlight = false;
        std::scoped_lock lock(mutex);
        markAll();
    }
};

namespace
{
/** Every live ImagePages, so a stopping renderer takes its device memory back first. */
struct Registry
{
    std::mutex mutex;
    std::vector<std::weak_ptr<ImagePages::Impl>> live;
    bool hooked = false;
};
Registry& registry()
{
    static Registry* r = new Registry;
    return *r;
}
} // namespace

ImagePages::ImagePages(int width, int height) : m(std::make_shared<Impl>())
{
    m->width = std::max(width, 1);
    m->height = std::max(height, 1);
    m->pagesX = (m->width + kImagePage - 1) / kImagePage;
    m->pagesY = (m->height + kImagePage - 1) / kImagePage;
    m->stale.assign(size_t(m->pagesX) * size_t(m->pagesY), 0);
    Registry& r = registry();
    std::scoped_lock lock(r.mutex);
    std::erase_if(r.live, [](const auto& w) { return w.expired(); });
    r.live.push_back(m);
    if (!std::exchange(r.hooked, true))
        Renderer::get().addStopHook([](VulkanContext& vk) {
            Registry& all = registry();
            std::scoped_lock hold(all.mutex);
            for (auto& w : all.live)
                if (auto p = w.lock())
                    p->release(vk);
        });
}

ImagePages::~ImagePages()
{
    if (Renderer& r = Renderer::get(); r.running())
        (void)r.runTask([st = m](VulkanContext& vk) {
            st->release(vk);
            return true;
        });
}

int ImagePages::pagesX() const { return m->pagesX; }
int ImagePages::pagesY() const { return m->pagesY; }

std::string ImagePages::setPlan(tex::Plan plan, Inputs inputs, std::vector<StoreTarget> stores, LoaderSource loader, bool coarse)
{
    LILA_ZONE();
    std::erase_if(stores, [](const StoreTarget& t) { return !t.image; });
    if (stores.empty())
        return "the set has no images";
    inputs.pages = true;
    inputs.pageSize = kImagePage;
    inputs.pageBatch = 64;
    const bool whole = !wholeExternals(plan, inputs.pagesAtPlanSize).empty();
    if (std::string err = m->ev.setPlan(std::move(plan), std::move(inputs)); !err.empty())
        return err;
    m->recoveries = 0;
    std::scoped_lock lock(m->mutex);
    m->stores = std::move(stores);
    m->loader = std::move(loader);
    m->coarse = m->coarse || coarse;
    m->wholeReads = whole;
    m->markAll();
    return {};
}

void ImagePages::invalidate(const std::array<int, 4>& t)
{
    const int x0 = std::max(t[0], 0) / kImagePage, y0 = std::max(t[1], 0) / kImagePage;
    const int x1 = std::min((t[2] + kImagePage - 1) / kImagePage, m->pagesX), y1 = std::min((t[3] + kImagePage - 1) / kImagePage, m->pagesY);
    std::scoped_lock lock(m->mutex);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
        {
            const uint32_t page = uint32_t(y * m->pagesX + x);
            if (!m->forgetAll)
                m->forget.insert(page);
            m->mark(page, kStale);
        }
}

void ImagePages::invalidateAll()
{
    std::scoped_lock lock(m->mutex);
    m->markAll();
}

void ImagePages::refreshExternals()
{
    m->ev.refreshExternals();
    std::scoped_lock lock(m->mutex);
    m->wholeChanged = true;
}

void ImagePages::setExternals(std::map<std::string, GpuImageRef> externals)
{
    m->ev.setExternals(std::move(externals));
    std::scoped_lock lock(m->mutex);
    m->wholeChanged = true;
}

bool ImagePages::readsWhole() const
{
    std::scoped_lock lock(m->mutex);
    return m->wholeReads;
}

bool ImagePages::idle() const
{
    std::scoped_lock lock(m->mutex);
    return m->staleCount == 0 && !m->wholeChanged && !m->coarse && !m->inFlight && m->ev.idle();
}

bool ImagePages::takeStored() { return m->storedNow.exchange(false); }

bool ImagePages::step(VulkanContext& vk, double budgetMs)
{
    LILA_ZONE();
    Impl& st = *m;
    if (!st.subReady)
    {
        st.sub.init(vk);
        st.subReady = true;
    }
    if (st.sub.busy())
    {
        // Waited on briefly, so the render thread goes back to drawing while the GPU works on it.
        if (!st.sub.poll(vk, 1'000'000))
            return false;
        st.inFlight = false;
        st.freeTemps(vk);
        if (st.slicePages)
        {
            const double ms = st.sub.gpuMs() / double(st.slicePages);
            // Slower is believed at once, faster within a few slices.
            st.msPerPage = std::clamp(std::max(ms, st.msPerPage * 0.3), 0.001, 50.0);
            std::scoped_lock lock(st.mutex);
            st.counts.eval.gpuMs += st.sub.gpuMs();
        }
        st.storedNow = true;
    }
    bool wholeChanged = false;
    {
        std::scoped_lock lock(st.mutex);
        wholeChanged = st.wholeChanged;
        if (!wholeChanged && !st.coarse && st.staleCount == 0 && st.ev.idle())
            return true;
    }
    st.ev.wake();
    if (wholeChanged || !st.ev.pagesReady())
    {
        const bool settled = st.ev.step(vk, budgetMs);
        if (!st.ev.pagesReady() || (wholeChanged && !settled))
            return false;
        std::scoped_lock lock(st.mutex);
        if (wholeChanged)
        {
            st.markAll();
            st.wholeChanged = false;
        }
    }

    std::vector<StoreTarget> targets;
    LoaderSource source;
    std::vector<uint32_t> pages;
    std::set<std::string> changing;
    uint8_t kind = kStale;
    bool coarse = false;
    {
        std::scoped_lock lock(st.mutex);
        coarse = st.coarse;
        if (!coarse && st.staleCount == 0)
        {
            st.hot.clear();
            return true;
        }
        // Before the pages stop counting as stale, so nobody finds this idle in between.
        st.inFlight = true;
        targets = st.stores;
        source = st.loader;
        if (!coarse)
        {
            const size_t limit = std::clamp<size_t>(size_t(budgetMs / st.msPerPage), 1, st.ev.pageBatch() * kStepRings);
            const uint32_t n = uint32_t(st.stale.size());
            uint32_t p = st.cursor < n ? st.cursor : 0;
            // Where a stroke runs ahead of the GPU first: those pages are under the user's eyes.
            kind = std::ranges::find(st.stale, kBehind) != st.stale.end() ? kBehind : kStale;
            changing = st.liveChannels;
            auto take = [&](uint32_t page) {
                if (pages.size() < limit && st.stale[page] == kind)
                {
                    pages.push_back(page);
                    st.mark(page, kCurrent);
                }
            };
            for (uint32_t page : st.hot)
                take(page);
            for (uint32_t k = 0; k < n && pages.size() < limit; ++k, p = p + 1 == n ? 0 : p + 1)
                take(p);
            st.cursor = p;
            st.applyForgets();
        }
    }
    if (kind == kBehind)
        st.keepReached(targets, changing);
    if (targets.empty())
    {
        // Nothing the stroke changes shows in an image.
        st.inFlight = false;
        return false;
    }
    size_t done = 0;
    bool failed = false;
    try
    {
        st.sub.launch(vk, [&](VkCommandBuffer cmd) {
            if (!st.prepareImages(vk, cmd, targets, st.temps))
            {
                failed = true;
                return;
            }
            const RegionSource load = source ? source(st.temps) : RegionSource{};
            if (coarse)
                st.recordCoarse(vk, cmd, targets, load);
            else
                done = st.recordFull(vk, cmd, pages, targets, load, st.staging, st.temps, 0, kStepRings, kind == kBehind ? &changing : nullptr);
        });
    }
    catch (...)
    {
        st.inFlight = false;
        st.freeTemps(vk);
        throw;
    }
    st.slicePages = done;
    std::scoped_lock lock(st.mutex);
    if (failed)
        throw std::runtime_error("no device memory for the texture set's images");
    if (coarse)
        st.coarse = false;
    for (size_t k = done; k < pages.size(); ++k)
        if (st.stale[pages[k]] == kCurrent)
            st.mark(pages[k], kind);
    st.counts.pages += done;
    return false;
}

bool ImagePages::recordNow(VulkanContext& vk, VkCommandBuffer cmd, std::span<const uint32_t> pages, const std::set<std::string>& changing,
                           std::vector<compute::Buffer>& temps)
{
    LILA_ZONE();
    Impl& st = *m;
    std::vector<StoreTarget> targets;
    LoaderSource source;
    st.lastLive = std::chrono::steady_clock::now();
    const bool ready = st.ev.pagesUsable();
    std::vector<uint32_t> now;
    size_t fits = 0;
    {
        std::scoped_lock lock(st.mutex);
        targets = st.stores;
        source = st.loader;
        // Another layer's or tool's channels: what is still behind on the last ones needs everything.
        if (st.liveChannels != changing)
        {
            for (uint32_t p = 0; p < uint32_t(st.stale.size()); ++p)
                if (st.stale[p] == kBehind)
                    st.stale[p] = kStale;
            st.liveChannels = changing;
        }
        st.applyForgets();
        if (st.hot.size() > 4096)
            st.hot.clear();
        st.hot.insert(pages.begin(), pages.end());
        // A page waiting for more than this stroke stays waiting: the step makes it whole, paint included.
        for (uint32_t p : pages)
            if (st.stale.at(p) != kStale)
                now.push_back(p);
        fits = std::min(now.size(), std::max<size_t>(size_t(kLiveBudgetMs / st.msPerLivePage), 4));
    }
    size_t done = 0;
    if (ready && !targets.empty())
    {
        st.keepReached(targets, changing);
        if (targets.empty())
            done = fits = now.size();
        else if (fits && st.prepareImages(vk, cmd, targets, temps))
            done = st.recordFull(vk, cmd, std::span(now).first(fits), targets, source ? source(temps) : RegionSource{}, st.liveStaging, temps, kStepRings,
                                 kLiveRings, &changing);
    }
    std::scoped_lock lock(st.mutex);
    for (size_t k = 0; k < now.size(); ++k)
        st.mark(now[k], k < done ? kCurrent : kBehind);
    st.counts.live += done;
    st.livePages = done;
    return done == pages.size();
}

void ImagePages::liveTook(double gpuMs)
{
    Impl& st = *m;
    std::scoped_lock lock(st.mutex);
    if (const size_t n = std::exchange(st.livePages, 0))
        st.msPerLivePage = std::clamp(std::max(gpuMs / double(n), st.msPerLivePage * 0.5), 0.002, 50.0);
}

bool ImagePages::trim(VulkanContext& vk, double keepSeconds)
{
    if (!idle() || m->sub.busy() || std::chrono::steady_clock::now() - m->lastLive < std::chrono::duration<double>(keepSeconds))
        return false;
    compute::destroy(vk, m->staging);
    m->ev.trim(vk);
    return true;
}

bool ImagePages::recover(VulkanContext& vk)
{
    Impl& st = *m;
    constexpr int kTries = 3;
    if (st.recoveries >= kTries)
        return false;
    ++st.recoveries;
    vkQueueWaitIdle(vk.queue);
    st.release(vk);
    st.ev.release(vk);
    compute::finishDestroys();
    return true;
}

ImagePages::PageStats ImagePages::stats() const
{
    const Stats eval = m->ev.stats();
    std::scoped_lock lock(m->mutex);
    PageStats s = m->counts;
    const double gpuMs = s.eval.gpuMs;
    s.eval = eval;
    s.eval.gpuMs += gpuMs;
    s.stale = m->staleCount;
    s.msPerPage = m->msPerPage;
    s.msPerLivePage = m->msPerLivePage;
    return s;
}

uint64_t wholeBufferBytes(const tex::Plan& plan, bool atPlanSize)
{
    const PageSplit split = splitPages(plan, atPlanSize);
    std::vector<uint8_t> paged = split.external;
    for (size_t i = 0; i < plan.passes.size(); ++i)
        if (split.pass[i])
            paged[size_t(plan.passes[i].output)] = 1;
    std::vector<uint8_t> used(plan.buffers.size(), 0);
    for (const Pass& p : plan.passes)
    {
        used[size_t(p.output)] = 1;
        for (int r : p.reads)
            used[size_t(r)] = 1;
        for (const auto& [id, r] : p.inputBuffers)
            used[size_t(r)] = 1;
    }
    uint64_t texels = 0;
    for (const BufferDesc& b : plan.buffers)
        if (const size_t id = size_t(b.id); used[id] && !paged[id])
            texels += b.width > 0 ? uint64_t(b.width) * uint64_t(b.height) : uint64_t(plan.width) * uint64_t(plan.height);
    return texels * kTexel;
}
} // namespace lila::render::texgpu
