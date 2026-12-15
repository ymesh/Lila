// Block compression for the texture streaming cache: one thread per 4x4 block. BC1 and BC7 (mode 6 only) fit the
// block's colours along their principal axis; BC4 and BC5 fit each channel's range.

struct EncodePush
{
    uint* src;   // RGBA8 texels, one uint each
    uint* dst;   // the blocks, 2 (BC1, BC4) or 4 (BC5, BC7) uints each
    uint width;
    uint height;
    uint blocksX;
    uint blocksY;
    uint format; // 0 BC1, 1 BC4, 2 BC5, 3 BC7
    uint perceptual;
};

[[vk::push_constant]] EncodePush ep;

float4 texel(uint2 block, uint i)
{
    uint x = min(block.x * 4 + (i & 3), ep.width - 1), y = min(block.y * 4 + (i >> 2), ep.height - 1);
    uint v = ep.src[y * ep.width + x];
    return float4(float(v & 0xff), float((v >> 8) & 0xff), float((v >> 16) & 0xff), float(v >> 24));
}

/** The dominant direction of the block's colours (rgb, or rgba with alpha), by power iteration on their covariance. */
float4 principalAxis(float4 px[16], float4 mean, bool alpha)
{
    float4x4 cov = float4x4(0.0);
    for (uint i = 0; i < 16; ++i)
    {
        float4 d = px[i] - mean;
        if (!alpha)
            d.w = 0.0;
        cov += float4x4(d * d.x, d * d.y, d * d.z, d * d.w);
    }
    float4 axis = float4(1.0, 1.0, 1.0, alpha ? 1.0 : 0.0);
    for (uint k = 0; k < 8; ++k)
    {
        float4 next = mul(cov, axis);
        float len = length(next);
        if (len < 1e-6)
            break;
        axis = next / len;
    }
    return axis;
}

uint pack565(float3 c)
{
    uint r = uint(clamp(round(c.r * 31.0 / 255.0), 0.0, 31.0));
    uint g = uint(clamp(round(c.g * 63.0 / 255.0), 0.0, 63.0));
    uint b = uint(clamp(round(c.b * 31.0 / 255.0), 0.0, 31.0));
    return (r << 11) | (g << 5) | b;
}

float3 unpack565(uint c)
{
    return float3(float((c >> 11) & 31) * 255.0 / 31.0, float((c >> 5) & 63) * 255.0 / 63.0, float(c & 31) * 255.0 / 31.0);
}

void encodeBC1(uint2 block, uint index)
{
    float4 px[16];
    float4 mean = float4(0.0);
    for (uint i = 0; i < 16; ++i)
    {
        px[i] = texel(block, i);
        mean += px[i];
    }
    mean /= 16.0;
    float4 axis = principalAxis(px, mean, false);
    float lo = 1e9, hi = -1e9;
    for (uint i = 0; i < 16; ++i)
    {
        float t = dot(px[i].rgb - mean.rgb, axis.rgb);
        lo = min(lo, t);
        hi = max(hi, t);
    }
    uint c0 = pack565(mean.rgb + axis.rgb * hi), c1 = pack565(mean.rgb + axis.rgb * lo);
    if (c0 < c1)
    {
        uint s = c0;
        c0 = c1;
        c1 = s;
    }
    float3 e0 = unpack565(c0), e1 = unpack565(c1);
    float3 palette[4] = { e0, e1, (2.0 * e0 + e1) / 3.0, (e0 + 2.0 * e1) / 3.0 };
    uint bits = 0;
    if (c0 != c1)
        for (uint i = 0; i < 16; ++i)
        {
            uint best = 0;
            float bestD = 1e30;
            for (uint k = 0; k < 4; ++k)
            {
                float3 d = px[i].rgb - palette[k];
                float dd = dot(d, d);
                if (dd < bestD)
                {
                    bestD = dd;
                    best = k;
                }
            }
            bits |= best << (i * 2);
        }
    ep.dst[index * 2] = c0 | (c1 << 16);
    ep.dst[index * 2 + 1] = bits;
}

/** Writes count low bits of value at bit pos of a little-endian bit stream over words, and moves pos past them. */
void put(inout uint words[4], inout uint pos, uint value, uint count)
{
    for (uint b = 0; b < count; ++b)
        words[(pos + b) >> 5] |= ((value >> b) & 1u) << ((pos + b) & 31);
    pos += count;
}

/** One channel as a BC4 block: 8 levels between its extremes. */
uint2 encodeChannel(uint2 block, uint channel)
{
    float v[16];
    float lo = 255.0, hi = 0.0;
    for (uint i = 0; i < 16; ++i)
    {
        v[i] = texel(block, i)[channel];
        lo = min(lo, v[i]);
        hi = max(hi, v[i]);
    }
    uint r0 = uint(hi), r1 = uint(lo);
    uint words[4] = { 0, 0, 0, 0 };
    uint pos = 0;
    put(words, pos, r0, 8);
    put(words, pos, r1, 8);
    for (uint i = 0; i < 16; ++i)
    {
        uint code = 0;
        if (r0 > r1)
        {
            // Codes 0 and 1 are the ends, 2 to 7 the steps between them from r0 down.
            float t = (float(r0) - v[i]) / float(r0 - r1) * 7.0;
            uint step = uint(clamp(round(t), 0.0, 7.0));
            code = step == 0 ? 0 : step == 7 ? 1 : step + 1;
        }
        put(words, pos, code, 3);
    }
    return uint2(words[0], words[1]);
}

/** BC7 mode 6: one subset, RGBA endpoints of 7 bits plus a p-bit each, 4-bit indices. */
void encodeBC7(uint2 block, uint index)
{
    float4 px[16];
    float4 mean = float4(0.0);
    for (uint i = 0; i < 16; ++i)
    {
        px[i] = texel(block, i);
        mean += px[i];
    }
    mean /= 16.0;
    float4 axis = principalAxis(px, mean, true);
    float lo = 1e9, hi = -1e9;
    for (uint i = 0; i < 16; ++i)
    {
        float t = dot(px[i] - mean, axis);
        lo = min(lo, t);
        hi = max(hi, t);
    }
    float4 e[2] = { clamp(mean + axis * lo, 0.0, 255.0), clamp(mean + axis * hi, 0.0, 255.0) };
    // Each endpoint's 7-bit values and p-bit: the shared low bit that lands it nearest.
    uint4 q[2];
    uint p[2];
    float4 ev[2];
    for (uint k = 0; k < 2; ++k)
    {
        float bestErr = 1e30;
        for (uint pb = 0; pb < 2; ++pb)
        {
            uint4 qq = uint4(clamp(round((e[k] - float(pb)) / 2.0), 0.0, 127.0));
            float4 v = float4(qq * 2 + pb);
            float4 d = v - e[k];
            float err = dot(d, d);
            if (err < bestErr)
            {
                bestErr = err;
                q[k] = qq;
                p[k] = pb;
                ev[k] = v;
            }
        }
    }
    const uint weights[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };
    uint idx[16];
    for (uint i = 0; i < 16; ++i)
    {
        uint best = 0;
        float bestD = 1e30;
        for (uint k = 0; k < 16; ++k)
        {
            float4 c = (ev[0] * float(64 - weights[k]) + ev[1] * float(weights[k]) + 32.0) / 64.0;
            float4 d = px[i] - c;
            float dd = dot(d, d);
            if (dd < bestD)
            {
                bestD = dd;
                best = k;
            }
        }
        idx[i] = best;
    }
    // The first texel's index has an implicit leading 0: swap the ends when it would need a 1.
    if (idx[0] >= 8)
    {
        uint4 tq = q[0];
        q[0] = q[1];
        q[1] = tq;
        uint tp = p[0];
        p[0] = p[1];
        p[1] = tp;
        for (uint i = 0; i < 16; ++i)
            idx[i] = 15 - idx[i];
    }
    uint words[4] = { 0, 0, 0, 0 };
    uint pos = 0;
    put(words, pos, 1u << 6, 7);
    for (uint c = 0; c < 4; ++c)
    {
        put(words, pos, q[0][c], 7);
        put(words, pos, q[1][c], 7);
    }
    put(words, pos, p[0], 1);
    put(words, pos, p[1], 1);
    put(words, pos, idx[0], 3);
    for (uint i = 1; i < 16; ++i)
        put(words, pos, idx[i], 4);
    for (uint w = 0; w < 4; ++w)
        ep.dst[index * 4 + w] = words[w];
}

[shader("compute")]
[numthreads(64, 1, 1)]
void bcEncodeCS(uint3 id: SV_DispatchThreadID)
{
    uint index = id.x;
    if (index >= ep.blocksX * ep.blocksY)
        return;
    uint2 block = uint2(index % ep.blocksX, index / ep.blocksX);
    if (ep.format == 0)
        encodeBC1(block, index);
    else if (ep.format == 1)
    {
        uint2 r = encodeChannel(block, 0);
        ep.dst[index * 2] = r.x;
        ep.dst[index * 2 + 1] = r.y;
    }
    else if (ep.format == 2)
    {
        uint2 r = encodeChannel(block, 0), g = encodeChannel(block, 1);
        ep.dst[index * 4] = r.x;
        ep.dst[index * 4 + 1] = r.y;
        ep.dst[index * 4 + 2] = g.x;
        ep.dst[index * 4 + 3] = g.y;
    }
    else
        encodeBC7(block, index);
}
