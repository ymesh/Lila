#pragma once

#include "render/TexEval.h"

#include <memory>
#include <span>

namespace lila::render::texgpu
{
/** A grid page's side in texels: the paint pages' size, so a page a stroke touched is one page here. */
constexpr int kImagePage = 128;

/**
 * One texture's viewport images kept up to date from a plan a page at a time: only pages marked stale are evaluated, so
 * an edit costs the texels it changed and the buffers it needs are a batch of pages, never the whole texture. A new plan
 * shows a coarse level of the whole texture at once and fills in the pages after it.
 */
class LILA_UI_API ImagePages
{
public:
    /** Makes the source of the plan's region externals; staging it needs goes to temps. Called on the render thread. */
    using LoaderSource = std::function<RegionSource(std::vector<compute::Buffer>& temps)>;

    ImagePages(int width, int height);
    ~ImagePages();
    ImagePages(const ImagePages&) = delete;
    ImagePages& operator=(const ImagePages&) = delete;

    /**
     * Compiles the plan and hands it to the next step with every page stale. inputs.pages and the sizes are set here.
     * coarse: show a coarse level first (leave it off when the images already show nearly the same). An empty string, or
     * why the plan can't run per page. Any thread but the render thread.
     */
    std::string setPlan(tex::Plan plan, Inputs inputs, std::vector<StoreTarget> stores, LoaderSource loader, bool coarse);
    /** Marks the pages over texels {x0, y0, x1, y1} stale. Any thread. */
    void invalidate(const std::array<int, 4>& texels);
    void invalidateAll();
    /** External images the plan reads whole have changed: what they feed is redone, then every page. Any thread. */
    void refreshExternals();
    /** The same, with images that replaced or joined the plan's (Evaluator::setExternals). */
    void setExternals(std::map<std::string, GpuImageRef> externals);
    /** Whether the plan reads an external whole, so a change to it can reach any page. Any thread. */
    bool readsWhole() const;

    /** Render thread: one slice of about budgetMs. True when nothing is left to do. Throws std::runtime_error on GPU failure. */
    bool step(VulkanContext& vk, double budgetMs);
    /**
     * Render thread: evaluates pages (grid ids, row major) into cmd right away, after whatever cmd already wrote to what
     * the loader reads. Only changing (External names) differ from the last call for a page that isn't stale. False when
     * the plan can't yet, or not all of them fit the time a frame has (the first ones go first): steps and later calls
     * make the rest. Only one submission recorded this way may be in flight at a time.
     */
    bool recordNow(VulkanContext& vk, VkCommandBuffer cmd, std::span<const uint32_t> pages, const std::set<std::string>& changing,
                   std::vector<compute::Buffer>& temps);
    /** The GPU time the last recordNow submission took, so the next one holds what fits a frame. Any thread. */
    void liveTook(double gpuMs);
    /** Every page is current. */
    bool idle() const;
    /** Whether a step has written the images since the last call. */
    bool takeStored();
    /** Frees the evaluator's device memory while idle and no stroke has used it for keepSeconds. */
    bool trim(VulkanContext& vk, double keepSeconds);

    int pagesX() const;
    int pagesY() const;
    /**
     * Render thread, after step threw: gives back what the plan holds on the device and starts it again, every page stale.
     * False when that has been tried enough for this plan.
     */
    bool recover(VulkanContext& vk);
    /** The plan's counts, with the pages made. */
    struct PageStats
    {
        Stats eval;
        size_t pages = 0, live = 0, stale = 0;
        double msPerPage = 0.0, msPerLivePage = 0.0;
    };
    PageStats stats() const;

    struct Impl;

private:
    std::shared_ptr<Impl> m;
};

/** Bytes of the buffers a pages plan (at its own size) keeps whole: what doesn't run per page. */
LILA_UI_API uint64_t wholeBufferBytes(const tex::Plan& plan, bool atPlanSize);
} // namespace lila::render::texgpu
