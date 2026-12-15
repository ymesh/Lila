#include "tex/States.h"

#include "ops/Command.h"
#include "scene/Node.h"
#include "tex/Sequence.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>

namespace lila::tex
{
std::string stateAttr(std::string_view state) { return "state_" + std::string(state); }

std::vector<std::string> statesIn(const Graph& g)
{
    std::vector<std::string> out;
    for (const GNode& n : g.nodes)
        if (n.values.is_object())
            if (auto it = n.values.find(kStateKey); it != n.values.end() && it->is_string() && !it->get<std::string>().empty())
                out.push_back(it->get<std::string>());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void setStateWeights(Graph& g, const std::map<std::string, double>& weights, double others)
{
    for (GNode& n : g.nodes)
    {
        if (!n.values.is_object())
            continue;
        auto it = n.values.find(kStateKey);
        if (it == n.values.end() || !it->is_string())
            continue;
        auto w = weights.find(it->get<std::string>());
        n.values["above"] = w != weights.end() ? w->second : others;
        n.values.erase(sequence::kDriversKey);
    }
}

std::map<std::string, double> stateWeights(scene::Node& set, const std::vector<std::string>& states)
{
    scene::Graph& g = scene::Graph::current();
    std::map<std::string, double> out;
    for (const std::string& s : states)
    {
        const int at = set.type().attrIndex(stateAttr(s));
        const json v = at < 0 ? json(1.0) : scene::toJson(g.value({set.id(), at}));
        out[s] = v.is_number() ? v.get<double>() : 1.0;
    }
    return out;
}

void ensureStateAttr(scene::Node& set, const std::string& state)
{
    const std::string attr = stateAttr(state);
    if (set.type().attrIndex(attr) >= 0)
        return;
    ops::execute("addAttr", {{"args", {set.name()}},
                             {"longName", attr},
                             {"niceName", "State " + state},
                             {"attributeType", "double"},
                             {"defaultValue", 1.0},
                             {"minValue", 0.0},
                             {"maxValue", 1.0},
                             {"keyable", true},
                             {"category", "Texture States"},
                             {"doc", "How much of the " + state + " texture state shows, 0 to 1. Connect a morph weight to drive it."}});
}

std::optional<PixelRect> changedRect(const std::vector<std::pair<const image::Image*, const image::Image*>>& pairs, float threshold, int pad,
                                     int align)
{
    int x0 = INT32_MAX, y0 = INT32_MAX, x1 = -1, y1 = -1, w = 0, h = 0;
    for (const auto& [base, state] : pairs)
    {
        if (!base || !state || base->width != state->width || base->height != state->height)
            continue;
        w = base->width;
        h = base->height;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const size_t i = (size_t(y) * size_t(w) + size_t(x)) * 4;
                for (size_t c = 0; c < 4; ++c)
                    if (std::abs(base->rgba[i + c] - state->rgba[i + c]) > threshold)
                    {
                        x0 = std::min(x0, x);
                        y0 = std::min(y0, y);
                        x1 = std::max(x1, x + 1);
                        y1 = std::max(y1, y + 1);
                        break;
                    }
            }
    }
    if (x1 < 0)
        return std::nullopt;
    align = std::max(align, 1);
    auto down = [&](int v) { return std::max(0, (v - pad) / align * align); };
    auto up = [&](int v, int limit) { return std::min(limit, (v + pad + align - 1) / align * align); };
    return PixelRect{down(x0), down(y0), up(x1, w), up(y1, h)};
}

AtlasLayout packAtlas(const std::vector<PixelRect>& rects, int gap)
{
    AtlasLayout best;
    if (rects.empty())
        return best;
    std::vector<size_t> order(rects.size());
    std::iota(order.begin(), order.end(), size_t(0));
    auto width = [&](size_t i) { return rects[i][2] - rects[i][0] + gap; };
    auto height = [&](size_t i) { return rects[i][3] - rects[i][1] + gap; };
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return height(a) > height(b); });
    int widest = 0;
    double area = 0.0;
    for (size_t i = 0; i < rects.size(); ++i)
    {
        widest = std::max(widest, width(i));
        area += double(width(i)) * double(height(i));
    }
    const int start = int(std::bit_ceil(unsigned(std::max({widest, 1, int(std::sqrt(area))}))));
    for (int w = start; w <= std::max(start, 16384); w *= 2)
    {
        AtlasLayout l;
        l.placements.resize(rects.size());
        int x = 0, y = 0, shelf = 0;
        for (size_t i : order)
        {
            if (x + width(i) > w)
            {
                x = 0;
                y += shelf;
                shelf = 0;
            }
            l.placements[i] = {x, y};
            x += width(i);
            shelf = std::max(shelf, height(i));
        }
        l.width = w;
        l.height = int(std::bit_ceil(unsigned(std::max(y + shelf, 1))));
        const auto score = [](const AtlasLayout& a) { return std::pair{double(a.width) * double(a.height), std::abs(a.width - a.height)}; };
        if (best.width == 0 || score(l) < score(best))
            best = std::move(l);
        if (best.height <= best.width)
            break;
    }
    return best;
}
} // namespace lila::tex
