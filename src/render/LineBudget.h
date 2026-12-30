#pragma once

#include <algorithm>
#include <cstddef>
#include <numeric>
#include <vector>

namespace lila::render
{
/**
 * How many bytes each line set may take when together they may take at most cap. Sets that fit an even share keep
 * everything; the ones over it are cut to the same size, so one huge set can't push out the others.
 */
inline std::vector<size_t> fitLineBudget(const std::vector<size_t>& bytes, size_t cap)
{
    if (std::accumulate(bytes.begin(), bytes.end(), size_t(0)) <= cap)
        return bytes;
    std::vector<size_t> sorted = bytes;
    std::sort(sorted.begin(), sorted.end());
    size_t left = cap, limit = 0;
    for (size_t i = 0; i < sorted.size(); ++i)
    {
        limit = left / (sorted.size() - i);
        if (sorted[i] > limit)
            break;
        left -= sorted[i];
    }
    std::vector<size_t> out = bytes;
    for (size_t& b : out)
        b = std::min(b, limit);
    return out;
}
} // namespace lila::render
