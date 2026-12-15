#include "core/Dds.h"

#include <bc7enc.h>
#include <rgbcx.h>

#include <tbb/parallel_for.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>

namespace lila::dds
{
namespace
{
void initEncoders()
{
    static std::once_flag once;
    std::call_once(once, [] {
        bc7enc_compress_block_init();
        rgbcx::init(rgbcx::bc1_approx_mode::cBC1Ideal);
    });
}

float toLinear(uint8_t v)
{
    static const std::array<float, 256> table = [] {
        std::array<float, 256> t{};
        for (int i = 0; i < 256; ++i)
        {
            const float c = float(i) / 255.0f;
            t[size_t(i)] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return t;
    }();
    return table[v];
}

uint8_t toSrgb8(float v)
{
    v = std::clamp(v, 0.0f, 1.0f);
    const float c = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
    return uint8_t(std::lround(c * 255.0f));
}

/** The next level down: 2x2 boxes, in linear light for sRGB colour, renormalized for a tangent-space normal map. */
std::vector<uint8_t> halve(const std::vector<uint8_t>& src, int w, int h, bool srgb, bool normalMap)
{
    const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
    std::vector<uint8_t> dst(size_t(nw) * size_t(nh) * 4);
    tbb::parallel_for(0, nh, [&](int y) {
        for (int x = 0; x < nw; ++x)
        {
            float sum[4] = {};
            for (int dy = 0; dy < 2; ++dy)
                for (int dx = 0; dx < 2; ++dx)
                {
                    const int sx = std::min(w - 1, x * 2 + dx), sy = std::min(h - 1, y * 2 + dy);
                    const uint8_t* p = &src[(size_t(sy) * size_t(w) + size_t(sx)) * 4];
                    for (int c = 0; c < 4; ++c)
                        sum[c] += srgb && c < 3 ? toLinear(p[c]) : float(p[c]) / 255.0f;
                }
            for (float& s : sum)
                s *= 0.25f;
            if (normalMap)
            {
                float n[3] = {sum[0] * 2.0f - 1.0f, sum[1] * 2.0f - 1.0f, sum[2] * 2.0f - 1.0f};
                const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                if (len > 1e-6f)
                    for (int c = 0; c < 3; ++c)
                        sum[c] = n[c] / len * 0.5f + 0.5f;
            }
            uint8_t* o = &dst[(size_t(y) * size_t(nw) + size_t(x)) * 4];
            for (int c = 0; c < 4; ++c)
                o[c] = srgb && c < 3 ? toSrgb8(sum[c]) : uint8_t(std::lround(std::clamp(sum[c], 0.0f, 1.0f) * 255.0f));
        }
    });
    return dst;
}
uint16_t floatToHalf(float f)
{
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000;
    const int exp = int((x >> 23) & 0xff) - 127 + 15;
    uint32_t mant = x & 0x7fffff;
    if (((x >> 23) & 0xff) == 0xff)
        return uint16_t(sign | 0x7c00 | (mant ? 0x200 : 0));
    if (exp >= 31)
        return uint16_t(sign | 0x7c00);
    if (exp <= 0)
    {
        if (exp < -10)
            return uint16_t(sign);
        mant |= 0x800000;
        const int shift = 14 - exp;
        uint32_t half = mant >> shift;
        if ((mant >> (shift - 1)) & 1)
            ++half;
        return uint16_t(sign | half);
    }
    uint32_t half = sign | uint32_t(exp) << 10 | mant >> 13;
    if (mant & 0x1000)
        ++half;
    return uint16_t(half);
}
} // namespace

namespace
{
std::mutex gEncoderMutex;
std::shared_ptr<const BlockEncoder> gEncoder;
} // namespace

void setBlockEncoder(BlockEncoder encoder)
{
    std::scoped_lock lock(gEncoderMutex);
    gEncoder = encoder ? std::make_shared<const BlockEncoder>(std::move(encoder)) : nullptr;
}

std::vector<uint8_t> encode(Format f, int width, int height, const uint8_t* rgba, bool srgb)
{
    if (width >= 64 && height >= 64 && (f == Format::BC1 || f == Format::BC4 || f == Format::BC5 || f == Format::BC7))
    {
        std::shared_ptr<const BlockEncoder> encoder;
        {
            std::scoped_lock lock(gEncoderMutex);
            encoder = gEncoder;
        }
        std::vector<uint8_t> out;
        if (encoder && (*encoder)(f, width, height, rgba, srgb, out))
            return out;
    }
    initEncoders();
    const int bw = std::max(1, (width + 3) / 4), bh = std::max(1, (height + 3) / 4), bytes = blockBytes(f);
    std::vector<uint8_t> out(size_t(bw) * size_t(bh) * size_t(bytes));
    if (bytes == 0)
        return out;
    bc7enc_compress_block_params bc7;
    bc7enc_compress_block_params_init(&bc7);
    if (!srgb)
        bc7enc_compress_block_params_init_linear_weights(&bc7);
    // Speed over the last fraction of a dB: textures compress on open, while the viewport waits for them.
    bc7.m_max_partitions = 16;
    bc7.m_uber_level = 0;
    tbb::parallel_for(0, bh, [&](int by) {
        uint8_t px[16 * 4];
        for (int bx = 0; bx < bw; ++bx)
        {
            // Edge blocks repeat the last row and column.
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x)
                {
                    const int sx = std::min(width - 1, bx * 4 + x), sy = std::min(height - 1, by * 4 + y);
                    std::memcpy(&px[(y * 4 + x) * 4], &rgba[(size_t(sy) * size_t(width) + size_t(sx)) * 4], 4);
                }
            uint8_t* dst = out.data() + (size_t(by) * size_t(bw) + size_t(bx)) * size_t(bytes);
            switch (f)
            {
            case Format::BC1: rgbcx::encode_bc1(10, dst, px, false, false); break;
            case Format::BC3: rgbcx::encode_bc3(10, dst, px); break;
            case Format::BC4: rgbcx::encode_bc4_hq(dst, px); break;
            case Format::BC5: rgbcx::encode_bc5_hq(dst, px); break;
            case Format::BC7: bc7enc_compress_block(dst, px, &bc7); break;
            default: std::memset(dst, 0, size_t(bytes)); break;
            }
        }
    });
    return out;
}

File compress(Format f, int width, int height, std::vector<uint8_t> rgba, bool srgb, bool normalMap)
{
    File out;
    out.width = width;
    out.height = height;
    out.format = f;
    out.srgb = srgb && f != Format::BC4 && f != Format::BC5;
    for (int w = width, h = height;; w = std::max(1, w / 2), h = std::max(1, h / 2))
    {
        std::vector<uint8_t> blocks = encode(f, w, h, rgba.data(), out.srgb);
        out.levels.push_back({w, h, out.data.size(), blocks.size()});
        out.data.insert(out.data.end(), blocks.begin(), blocks.end());
        if (w == 1 && h == 1)
            break;
        rgba = halve(rgba, w, h, srgb, normalMap);
    }
    return out;
}

File halfChain(int width, int height, std::vector<float> rgba)
{
    File out;
    out.width = width;
    out.height = height;
    out.format = Format::RGBA16F;
    for (int w = width, h = height;; )
    {
        const size_t n = size_t(w) * size_t(h) * 4;
        const size_t at = out.data.size();
        out.data.resize(at + n * 2);
        for (size_t i = 0; i < n; ++i)
        {
            const uint16_t v = floatToHalf(rgba[i]);
            std::memcpy(out.data.data() + at + i * 2, &v, 2);
        }
        out.levels.push_back({w, h, at, n * 2});
        if (w == 1 && h == 1)
            break;
        const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
        std::vector<float> next(size_t(nw) * size_t(nh) * 4);
        tbb::parallel_for(0, nh, [&](int y) {
            for (int x = 0; x < nw; ++x)
                for (int c = 0; c < 4; ++c)
                {
                    float sum = 0.0f;
                    for (int k = 0; k < 4; ++k)
                    {
                        const int sx = std::min(w - 1, x * 2 + (k & 1)), sy = std::min(h - 1, y * 2 + (k >> 1));
                        sum += rgba[(size_t(sy) * size_t(w) + size_t(sx)) * 4 + size_t(c)];
                    }
                    next[(size_t(y) * size_t(nw) + size_t(x)) * 4 + size_t(c)] = sum * 0.25f;
                }
        });
        rgba = std::move(next);
        w = nw;
        h = nh;
    }
    return out;
}
} // namespace lila::dds
