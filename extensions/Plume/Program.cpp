// Compiling a Plume graph to Slang, and running it on the CPU.

#include "Program.h"

#include "Plume.h"

#include <lila/GeometryNodes.h>
#include <lila/Mesh.h>
#include <lila/Paths.h>
#include <lila/Profile.h>
#include <lila/Simulation.h>
#include <lila/SlangRuntime.h>
#include <lila/Transform.h>

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <stdexcept>

using namespace lila;

namespace plume
{
namespace
{
using gn::GNode;
using gn::Group;
using SocketKind = gn::SocketType;

constexpr int kHeaderSlots = 3;

/** Bindings, grid access and the functions node expressions call. Each cell is three float4s in the arena: scalars, then
 *  velocity and solid, then the custom grids, and after them the distances to the meshes it masks by. */
constexpr const char* kPrelude = R"(
struct TexPassHeader { float4 res; float4 uv; };
[[vk::binding(0, 0)]] ConstantBuffer<TexPassHeader> gPass;
[[vk::binding(1, 0)]] StructuredBuffer<float4> gU;
[[vk::binding(2, 0)]] StructuredBuffer<float4> gArena;
[[vk::binding(3, 0)]] RWStructuredBuffer<float4> gOut;

int3 pDims() { return int3(gU[0].xyz); }
float pVoxel() { return gU[0].w; }
float3 pOrigin() { return gU[1].xyz; }
float pDt() { return gU[1].w; }
float pTime() { return gU[2].x; }
float pFrame() { return gU[2].y; }
uint pCount() { int3 d = pDims(); return uint(d.x * d.y * d.z); }
float4 pCell(uint block, int3 c)
{
    int3 d = pDims();
    c = clamp(c, int3(0, 0, 0), d - 1);
    return gArena[block * pCount() + uint(c.x + d.x * (c.y + d.y * c.z))];
}
/** A block's four values at a domain-space position, trilinear. */
float4 pAt(uint block, float3 p)
{
    float3 x = (p - pOrigin()) / pVoxel() - 0.5;
    int3 b = int3(floor(x));
    float3 f = x - float3(b);
    float4 r = float4(0.0, 0.0, 0.0, 0.0);
    for (int k = 0; k < 8; ++k)
    {
        int3 o = int3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
        float w = ((k & 1) != 0 ? f.x : 1.0 - f.x) * ((k & 2) != 0 ? f.y : 1.0 - f.y) * ((k & 4) != 0 ? f.z : 1.0 - f.z);
        r += pCell(block, b + o) * w;
    }
    return r;
}
float3 pGradient(uint block, uint channel, float3 p)
{
    float h = pVoxel();
    float3 g;
    g.x = pAt(block, p + float3(h, 0, 0))[channel] - pAt(block, p - float3(h, 0, 0))[channel];
    g.y = pAt(block, p + float3(0, h, 0))[channel] - pAt(block, p - float3(0, h, 0))[channel];
    g.z = pAt(block, p + float3(0, 0, h))[channel] - pAt(block, p - float3(0, 0, h))[channel];
    return g / (2.0 * h);
}
float3 pCurl(float3 p)
{
    float h = pVoxel();
    float3 dx = pAt(1, p + float3(h, 0, 0)).xyz - pAt(1, p - float3(h, 0, 0)).xyz;
    float3 dy = pAt(1, p + float3(0, h, 0)).xyz - pAt(1, p - float3(0, h, 0)).xyz;
    float3 dz = pAt(1, p + float3(0, 0, h)).xyz - pAt(1, p - float3(0, 0, h)).xyz;
    return float3(dy.z - dz.y, dz.x - dx.z, dx.y - dy.x) / (2.0 * h);
}
float mDiv(float a, float b) { return b == 0.0 ? 0.0 : a / b; }
float3 mDiv3(float3 a, float3 b) { return float3(mDiv(a.x, b.x), mDiv(a.y, b.y), mDiv(a.z, b.z)); }
float mPow(float a, float b) { return a < 0.0 ? (b == floor(b) ? (fmod(abs(b), 2.0) == 1.0 ? -pow(-a, b) : pow(-a, b)) : 0.0) : pow(a, b); }
float mLog(float a, float b) { return a > 0.0 && b > 0.0 && b != 1.0 ? log(a) / log(b) : 0.0; }
float mFmod(float a, float b) { return b == 0.0 ? 0.0 : a - b * trunc(a / b); }
float mFloorMod(float a, float b) { return b == 0.0 ? 0.0 : a - b * floor(a / b); }
float mWrap(float v, float hi, float lo) { float r = hi - lo; return r == 0.0 ? lo : v - r * floor((v - lo) / r); }
float mPing(float a, float s) { return s == 0.0 ? 0.0 : abs(mFloorMod(a - s, 2.0 * s) - s); }
float mSnap(float a, float b) { return b == 0.0 ? 0.0 : floor(a / b) * b; }
float mSmoothStep(float x, float lo, float hi)
{
    if (lo == hi)
        return x < lo ? 0.0 : 1.0;
    float t = clamp((x - lo) / (hi - lo), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
float mSmoothMin(float a, float b, float k)
{
    if (k <= 0.0)
        return min(a, b);
    float h = max(k - abs(a - b), 0.0) / k;
    return min(a, b) - h * h * h * k / 6.0;
}
float3 mNormal(float3 a) { float l = length(a); return l > 1e-12 ? a / l : float3(0.0, 0.0, 0.0); }
float3 mProject(float3 a, float3 b) { float l = dot(b, b); return l > 0.0 ? b * (dot(a, b) / l) : float3(0.0, 0.0, 0.0); }
float3 mReflect(float3 a, float3 b) { float3 n = mNormal(b); return a - 2.0 * dot(a, n) * n; }
float mRange(float v, float f0, float f1, float t0, float t1, float steps, int kind, bool held)
{
    float t = f1 == f0 ? 0.0 : (v - f0) / (f1 - f0);
    if (kind == 1)
        t = steps > 0.0 ? floor(t * (steps + 1.0)) / steps : t;
    else if (kind == 2)
    {
        t = clamp(t, 0.0, 1.0);
        t = t * t * (3.0 - 2.0 * t);
    }
    else if (kind == 3)
    {
        t = clamp(t, 0.0, 1.0);
        t = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
    }
    if (held)
        t = clamp(t, 0.0, 1.0);
    return t0 + (t1 - t0) * t;
}
uint pHash(int3 c)
{
    uint h = uint(c.x) * 0x8da6b343u ^ uint(c.y) * 0xd8163841u ^ uint(c.z) * 0xcb1ab31fu;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h;
}
float pCorner(int3 c, float3 f)
{
    uint h = pHash(c) % 12u;
    float u = h < 8u ? f.x : f.y, v = h < 4u ? f.y : f.z;
    return ((h & 1u) != 0u ? -u : u) + ((h & 2u) != 0u ? -v : v);
}
float pNoise(float3 p)
{
    int3 b = int3(floor(p));
    float3 f = p - float3(b);
    float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float n[8];
    for (int k = 0; k < 8; ++k)
    {
        int3 o = int3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
        n[k] = pCorner(b + o, f - float3(o));
    }
    float a = lerp(lerp(n[0], n[1], u.x), lerp(n[2], n[3], u.x), u.y);
    float c = lerp(lerp(n[4], n[5], u.x), lerp(n[6], n[7], u.x), u.y);
    return lerp(a, c, u.z);
}
float pFbm(float3 p, float detail, float rough, float lac, float distort)
{
    if (distort != 0.0)
        p += float3(pNoise(p + float3(13.5, 0, 0)), pNoise(p + float3(0, 47.2, 0)), pNoise(p + float3(0, 0, 91.7))) * distort;
    detail = clamp(detail, 0.0, 15.0);
    float amp = 1.0, sum = 0.0, norm = 0.0, freq = 1.0;
    int octaves = int(detail);
    for (int o = 0; o <= octaves; ++o)
    {
        sum += pNoise(p * freq) * amp;
        norm += amp;
        amp *= rough;
        freq *= lac;
    }
    float rest = detail - float(octaves);
    float value = sum / norm;
    if (rest > 0.0)
        value = lerp(value, (sum + pNoise(p * freq) * amp) / (norm + amp), rest);
    return 0.5 + 0.5 * value;
}
float3 pCurlNoise(float3 p, float time)
{
    float3 q = p + float3(0.0, -time, 0.0);
    float e = 0.05;
    float3 x = float3(e, 0, 0), y = float3(0, e, 0), z = float3(0, 0, e);
    float3 o1 = float3(31.7, 5.1, 9.3), o2 = float3(63.4, 17.9, 71.3);
    float d1y = pNoise(q + y) - pNoise(q - y), d1z = pNoise(q + z) - pNoise(q - z);
    float d2x = pNoise(q + o1 + x) - pNoise(q + o1 - x), d2z = pNoise(q + o1 + z) - pNoise(q + o1 - z);
    float d3x = pNoise(q + o2 + x) - pNoise(q + o2 - x), d3y = pNoise(q + o2 + y) - pNoise(q + o2 - y);
    return float3(d3y - d2z, d1z - d3x, d2x - d1y) / (2.0 * e);
}
float pSoft(float distance, float softness) { return clamp(0.5 - distance / max(softness, 1e-4), 0.0, 1.0); }
float pBox(float3 q, float3 h) { float3 d = abs(q) - h; return length(max(d, float3(0.0, 0.0, 0.0))) + min(max(max(d.x, d.y), d.z), 0.0); }
float pCylinder(float3 q, float r, float h)
{
    float2 e = float2(length(q.xz) - r, abs(q.y) - h * 0.5);
    return min(max(e.x, e.y), 0.0) + length(max(e, float2(0.0, 0.0)));
}
/** A 32-point curve held in eight values from slot. */
float pCurve(uint slot, float x)
{
    float t = clamp(x, 0.0, 1.0) * 31.0;
    uint i = min(uint(t), 30u);
    float a = gU[slot + i / 4u][i % 4u], b = gU[slot + (i + 1u) / 4u][(i + 1u) % 4u];
    return lerp(a, b, t - float(i));
}
)"
R"(
float pNoise4(float4 p)
{
    int4 b = int4(floor(p));
    float4 f = p - float4(b);
    float4 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float n[16];
    for (int k = 0; k < 16; ++k)
    {
        int4 o = int4(k & 1, (k >> 1) & 1, (k >> 2) & 1, (k >> 3) & 1);
        uint h = pHash(b.xyz + o.xyz + int3(b.w + o.w) * int3(7919, 104729, 1299709)) & 31u;
        float4 d = f - float4(o);
        float sum = 0.0;
        uint bit = 0u;
        for (uint a = 0u; a < 4u; ++a)
        {
            if (a == (h >> 3))
                continue;
            sum += ((h >> bit) & 1u) != 0u ? -d[a] : d[a];
            ++bit;
        }
        n[k] = sum;
    }
    int count = 16;
    for (int axis = 0; axis < 4; ++axis)
    {
        count /= 2;
        for (int k = 0; k < count; ++k)
            n[k] = lerp(n[2 * k], n[2 * k + 1], u[axis]);
    }
    return n[0] * 0.5;
}
float pFbm4(float4 p, float detail, float rough, float lac, float distort)
{
    if (distort != 0.0)
        p += float4(pNoise4(p + float4(13.5, 0, 0, 0)), pNoise4(p + float4(0, 47.2, 0, 0)), pNoise4(p + float4(0, 0, 91.7, 0)), pNoise4(p + float4(0, 0, 0, 27.3))) * distort;
    detail = clamp(detail, 0.0, 15.0);
    float amp = 1.0, sum = 0.0, norm = 0.0, freq = 1.0;
    int octaves = int(detail);
    for (int o = 0; o <= octaves; ++o)
    {
        sum += pNoise4(p * freq) * amp;
        norm += amp;
        amp *= rough;
        freq *= lac;
    }
    float rest = detail - float(octaves);
    float value = sum / norm;
    if (rest > 0.0)
        value = lerp(value, (sum + pNoise4(p * freq) * amp) / (norm + amp), rest);
    return 0.5 + 0.5 * value;
}
uint pRot(uint x, int k) { return (x << k) | (x >> (32 - k)); }
float pJenkins(float x, float y, int n)
{
    uint a = 0xdeadbeefu + (uint(n) << 2) + 13u, b = a, c = a;
    a += asuint(x);
    if (n > 1)
        b += asuint(y);
    c ^= b; c -= pRot(b, 14);
    a ^= c; a -= pRot(c, 11);
    b ^= a; b -= pRot(a, 25);
    c ^= b; c -= pRot(b, 16);
    a ^= c; a -= pRot(c, 4);
    b ^= a; b -= pRot(a, 14);
    c ^= b; c -= pRot(b, 24);
    return float(c) / 4294967295.0;
}
/** The Voronoi node's integer hash: pcgNd over the cell, 0 to 1 per component. */
float4 pCellHash(int4 cell, int n)
{
    uint4 v = uint4(cell) * 1664525u + 1013904223u;
    for (int round = 0; round < 2; ++round)
    {
        if (n == 2)
        {
            v.x += v.y * 1664525u;
            v.y += v.x * 1664525u;
        }
        else if (n == 3)
        {
            v.x += v.y * v.z;
            v.y += v.z * v.x;
            v.z += v.x * v.y;
        }
        else
        {
            v.x += v.y * v.w;
            v.y += v.z * v.x;
            v.z += v.x * v.y;
            v.w += v.y * v.z;
        }
        if (round == 0)
        {
            // Arithmetic shift, as the node's signed ints shift.
            v.x ^= uint(int(v.x) >> 16);
            v.y ^= uint(int(v.y) >> 16);
            v.z ^= uint(int(v.z) >> 16);
            v.w ^= uint(int(v.w) >> 16);
        }
    }
    return float4(v & 0x7FFFFFFFu) * (1.0 / 2147483647.0);
}
struct PVoronoi
{
    float distance;
    float3 color;
    float4 position;
};
float4 pJitter(float4 cell, int n)
{
    if (n == 1)
        return float4(pJenkins(cell.x, 0.0, 1), 0.0, 0.0, 0.0);
    float4 h = pCellHash(int4(cell), n);
    return n == 2 ? float4(h.xy, 0.0, 0.0) : n == 3 ? float4(h.xyz, 0.0) : h;
}
float3 pCellColor(float4 cell, int n)
{
    if (n == 1)
        return float3(pJenkins(cell.x, 0.0, 1), pJenkins(cell.x, 1.0, 2), pJenkins(cell.x, 2.0, 2));
    return pCellHash(int4(cell), n == 2 ? 3 : n).xyz;
}
float pMetric(float4 a, float4 b, int metric, float exponent, int n)
{
    float4 d = abs(a - b);
    if (n == 1)
        return d.x;
    if (metric == 1)
        return d.x + d.y + d.z + d.w;
    if (metric == 2)
        return max(max(d.x, d.y), max(d.z, d.w));
    if (metric == 3)
    {
        float s = 0.0;
        for (int i = 0; i < n; ++i)
            s += pow(d[i], exponent);
        return pow(s, 1.0 / exponent);
    }
    return length(a - b);
}
float4 pOffset(int k, int r, int n)
{
    float4 o = float4(0.0, 0.0, 0.0, 0.0);
    int side = 2 * r + 1;
    for (int i = 0; i < n; ++i)
    {
        o[i] = float(k % side - r);
        k /= side;
    }
    return o;
}
int pPower(int b, int n) { int r = 1; for (int i = 0; i < n; ++i) r *= b; return r; }
/** One octave. feature: 0 F1, 1 F2, 2 smooth F1, 3 distance to edge, 4 sphere radius. */
PVoronoi pVoronoiCell(float4 coord, int n, int feature, int metric, float exponent, float randomness, float smoothness)
{
    PVoronoi r;
    float4 cell = floor(coord), local = coord - cell, zero = float4(0.0, 0.0, 0.0, 0.0);
    r.distance = 0.0;
    r.color = float3(0.0, 0.0, 0.0);
    r.position = zero;
    if (feature == 2 && smoothness > 0.0)
    {
        float dist = 0.0, h = -1.0;
        float4 pos = zero;
        for (int k = 0; k < pPower(5, n); ++k)
        {
            float4 off = pOffset(k, 2, n), pt = off + pJitter(cell + off, n) * randomness;
            float d = pMetric(pt, local, metric, exponent, n);
            float t = clamp(0.5 + 0.5 * (dist - d) / smoothness, 0.0, 1.0);
            h = h == -1.0 ? 1.0 : t * t * (3.0 - 2.0 * t);
            float fix = smoothness * h * (1.0 - h);
            dist = lerp(dist, d, h) - fix;
            fix /= 1.0 + 3.0 * smoothness;
            r.color = lerp(r.color, pCellColor(cell + off, n), h) - fix;
            pos = lerp(pos, pt, h);
            for (int i = 0; i < n; ++i)
                pos[i] -= fix;
        }
        r.distance = dist;
        r.position = cell + pos;
        return r;
    }
    if (feature == 3 && n == 1)
    {
        float mid = pJitter(cell, 1).x * randomness;
        float left = -1.0 + pJitter(cell - float4(1, 0, 0, 0), 1).x * randomness;
        float right = 1.0 + pJitter(cell + float4(1, 0, 0, 0), 1).x * randomness;
        r.distance = min(abs((mid + left) * 0.5 - local.x), abs((mid + right) * 0.5 - local.x));
        return r;
    }
    float d1 = 1e30, d2 = 1e30;
    float4 off1 = zero, off2 = zero, pos1 = zero, pos2 = zero;
    int kernelSize = pPower(3, n);
    for (int k = 0; k < kernelSize; ++k)
    {
        float4 off = pOffset(k, 1, n), pt = off + pJitter(cell + off, n) * randomness;
        float d = feature >= 3 ? length(pt - local) : pMetric(pt, local, metric, exponent, n);
        if (d < d1)
        {
            d2 = d1; off2 = off1; pos2 = pos1;
            d1 = d; off1 = off; pos1 = pt;
        }
        else if (d < d2)
        {
            d2 = d; off2 = off; pos2 = pt;
        }
    }
    if (feature >= 3)
    {
        float best = 1e30;
        for (int k = 0; k < kernelSize; ++k)
        {
            float4 off = pOffset(k, 1, n);
            if (feature == 4)
            {
                if (k == (kernelSize - 1) / 2)
                    continue;
                off += off1;
                best = min(best, length(pos1 - (off + pJitter(cell + off, n) * randomness)));
                continue;
            }
            float4 v = off + pJitter(cell + off, n) * randomness - local, c = pos1 - local, perp = v - c;
            if (dot(perp, perp) > 0.0001)
                best = min(best, dot((c + v) * 0.5, normalize(perp)));
        }
        r.distance = feature == 4 ? best * 0.5 : best;
        return r;
    }
    r.distance = feature == 1 ? d2 : d1;
    r.color = pCellColor(cell + (feature == 1 ? off2 : off1), n);
    r.position = cell + (feature == 1 ? pos2 : pos1);
    return r;
}
PVoronoi pVoronoi(float4 coord, int n, int feature, int metric, bool normalized, float detail, float rough, float lac, float smoothness, float exponent, float randomness, float scale)
{
    detail = clamp(detail, 0.0, 15.0);
    rough = clamp(rough, 0.0, 1.0);
    randomness = clamp(randomness, 0.0, 1.0);
    smoothness = clamp(smoothness * 0.5, 0.0, 0.5);
    if (feature == 4)
        return pVoronoiCell(coord, n, 4, metric, exponent, randomness, smoothness);
    float reach = 0.5 + 0.5 * randomness;
    float4 far = float4(reach, n > 1 ? reach : 0.0, n > 2 ? reach : 0.0, n > 3 ? reach : 0.0);
    float most = feature == 3 ? reach : pMetric(float4(0.0, 0.0, 0.0, 0.0), far, metric, exponent, n) * (feature == 1 ? 2.0 : 1.0);
    float amplitude = 1.0, sum = feature == 3 ? most : 0.0, freq = 1.0;
    bool single = detail == 0.0 || rough == 0.0;
    PVoronoi r;
    r.distance = feature == 3 ? 8.0 : 0.0;
    r.color = float3(0.0, 0.0, 0.0);
    r.position = float4(0.0, 0.0, 0.0, 0.0);
    int last = int(ceil(detail));
    for (int i = 0; i <= last; ++i)
    {
        PVoronoi o = pVoronoiCell(coord * freq, n, feature, metric, exponent, randomness, smoothness);
        if (single)
        {
            if (feature != 3)
                sum = 1.0;
            r = o;
            break;
        }
        bool whole = float(i) <= detail;
        float rest = detail - floor(detail);
        if (!whole && rest == 0.0)
            break;
        if (feature == 3)
        {
            float s = lerp(sum, most / freq, amplitude), d = lerp(r.distance, min(r.distance, o.distance / freq), amplitude);
            if (whole)
            {
                sum = s;
                r.distance = d;
            }
            else
            {
                sum = lerp(sum, s, rest);
                r.distance = lerp(r.distance, min(r.distance, d), rest);
            }
        }
        else
        {
            float k = whole ? 1.0 : rest;
            sum = lerp(sum, sum + amplitude, k);
            r.distance = lerp(r.distance, r.distance + o.distance * amplitude, k);
            r.color = lerp(r.color, r.color + o.color * amplitude, k);
            r.position = lerp(r.position, lerp(r.position, o.position / freq, amplitude), k);
        }
        freq *= lac;
        amplitude *= rough;
    }
    if (normalized)
    {
        r.distance /= feature == 3 ? sum : sum * most;
        if (feature != 3)
            r.color /= sum;
    }
    r.position = scale != 0.0 ? r.position / scale : float4(0.0, 0.0, 0.0, 0.0);
    return r;
}
)";

struct Expr
{
    std::string code;
    SocketKind type = SocketKind::Float;
};

std::string convert(const Expr& e, SocketKind to)
{
    if (e.type == to)
        return e.code;
    const bool fromVector = e.type == SocketKind::Vector, toVector = to == SocketKind::Vector;
    if (toVector)
        return e.type == SocketKind::Bool ? "((" + e.code + ") ? float3(1.0, 1.0, 1.0) : float3(0.0, 0.0, 0.0))" : "float3(" + e.code + ", " + e.code + ", " + e.code + ")";
    if (fromVector)
    {
        const std::string mean = "dot(" + e.code + ", float3(0.333333, 0.333333, 0.333333))";
        return to == SocketKind::Bool ? "(length(" + e.code + ") > 0.0)" : mean;
    }
    if (to == SocketKind::Bool)
        return "((" + e.code + ") > 0.0)";
    if (e.type == SocketKind::Bool)
        return "((" + e.code + ") ? 1.0 : 0.0)";
    return to == SocketKind::Int ? "trunc(" + e.code + ")" : e.code;
}

const char* slangType(SocketKind t) { return t == SocketKind::Vector ? "float3" : t == SocketKind::Bool ? "bool" : "float"; }

/** A group being compiled, and for a nested one the call site its inputs come from. */
struct Scope
{
    const Group* group = nullptr;
    const Scope* parent = nullptr;
    const GNode* call = nullptr;
    std::string path;
};

class Compiler
{
public:
    Compiler(scene::Graph& g, const scene::Node* domain, Program& program, ProgramValues& values) : mG(g), mDomain(domain), mProgram(program), mValues(values) {}

    void run(const Group& group)
    {
        Scope top{&group, nullptr, nullptr, ""};
        collectCustom(top);
        for (int s = 0; s < kStageCount; ++s)
        {
            mBody.clear();
            mMemo.clear();
            mCounter = 0;
            mStage = Stage(s);
            mAny = mVelocity = false;
            mFunctions.clear();
            sinks(top);
            if (!mAny)
                continue;
            StageCode& code = mProgram.stages[size_t(s)];
            code.writesVelocity = mVelocity;
            code.source = std::string(kPrelude) + mFunctions +
                          R"(
[shader("compute")]
[numthreads(64, 1, 1)]
void texMain(uint3 id : SV_DispatchThreadID)
{
    uint cell = id.x + id.y * 4194240u;
    uint count = pCount();
    if (cell >= count || gPass.res.x < 0.0)
        return;
    int3 d = pDims();
    int3 c = int3(int(cell) % d.x, (int(cell) / d.x) % d.y, int(cell) / (d.x * d.y));
    float3 P = pOrigin() + (float3(c) + 0.5) * pVoxel();
    float4 S = gArena[cell];
    float4 V = gArena[count + cell];
    float4 C = gArena[2u * count + cell];
    float3 A = float3(0.0, 0.0, 0.0);
    float solid = V.w;
    float dt = pDt();
)" + mBody + R"(    gOut[cell] = float4(max(S.xyz, float3(0.0, 0.0, 0.0)), clamp(S.w, 0.0, 1.0));
    gOut[count + cell] = float4(A, solid);
    gOut[2u * count + cell] = C;
}
)";
            code.hash = scene::sim::hashBytes(code.source.data(), code.source.size());
            mProgram.hash = scene::sim::hashBytes(&code.hash, sizeof code.hash, mProgram.hash + uint64_t(s));
        }
        for (size_t i = 0; i < mProgram.custom.size(); ++i)
            mProgram.hash = scene::sim::hashBytes(mProgram.custom[i].data(), mProgram.custom[i].size(), mProgram.hash + (mProgram.carried[i] ? 2 : 1));
        mValues.hash = scene::sim::hashBytes(mValues.values.data(), mValues.values.size() * sizeof(glm::vec4), 17);
    }

private:
    [[noreturn]] void fail(const Scope& s, const GNode& n, const std::string& why) const
    {
        throw std::invalid_argument("graph node " + s.path + n.name + ": " + why);
    }

    std::string prop(const GNode& n, const char* id) const
    {
        const gn::NodeDecl* d = gn::findDecl(n.type);
        return d ? d->propValue(n, id) : std::string();
    }

    int customSlot(const Scope& s, const GNode& n, const std::string& name)
    {
        if (name.empty())
            fail(s, n, "name the custom grid");
        auto it = std::find(mProgram.custom.begin(), mProgram.custom.end(), name);
        if (it != mProgram.custom.end())
            return int(it - mProgram.custom.begin());
        if (int(mProgram.custom.size()) >= kCustomGrids)
            fail(s, n, "a graph holds up to " + std::to_string(kCustomGrids) + " custom grids");
        mProgram.custom.push_back(name);
        return int(mProgram.custom.size()) - 1;
    }

    int meshSlot(const Scope& s, const GNode& n)
    {
        const std::string name = prop(n, "mesh");
        const scene::Node* m = name.empty() ? nullptr : mG.find(name);
        if (!m || !m->type().isA("mesh"))
            fail(s, n, name.empty() ? "pick a mesh" : "no mesh named '" + name + "'");
        const std::string path = m->path();
        auto it = std::find(mProgram.meshes.begin(), mProgram.meshes.end(), path);
        if (it != mProgram.meshes.end())
            return int(it - mProgram.meshes.begin());
        if (int(mProgram.meshes.size()) >= kMeshMasks)
            fail(s, n, "a graph masks by up to " + std::to_string(kMeshMasks) + " meshes");
        mProgram.meshes.push_back(path);
        return int(mProgram.meshes.size()) - 1;
    }

    /** Custom grids in node order first, so every stage agrees on their slots. */
    void collectCustom(const Scope& s)
    {
        for (const GNode& n : s.group->nodes)
        {
            if (n.type == "PlumeSet" && prop(n, "grid") == "custom" && !n.muted)
                mProgram.carried[size_t(customSlot(s, n, prop(n, "name")))] |= prop(n, "carried") != "false";
            else if (n.type == "PlumeCustomGrid")
                customSlot(s, n, prop(n, "name"));
            else if (n.type == gn::kGroupNodeDeclType && !n.muted)
                nested(s, n, [&](const Scope& inner) { collectCustom(inner); });
        }
    }

    template <class F> void nested(const Scope& s, const GNode& n, F&& f)
    {
        const std::string name = prop(n, "group");
        auto it = s.group->subgroups.find(name);
        if (it == s.group->subgroups.end())
            fail(s, n, "its group '" + name + "' is missing");
        for (const Scope* up = &s; up; up = up->parent)
            if (up->group->name == name)
                fail(s, n, "the group contains itself");
        const std::string key = s.path + n.name;
        auto& kept = mGroups[key];
        if (!kept)
            kept = std::make_unique<Group>(Group::fromJson(it->second));
        Scope inner{kept.get(), &s, &n, s.path + n.name + "/"};
        f(inner);
    }

    void sinks(const Scope& s)
    {
        for (const GNode& n : s.group->nodes)
        {
            if (n.muted)
                continue;
            if (n.type == gn::kGroupNodeDeclType)
                nested(s, n, [&](const Scope& inner) { sinks(inner); });
            else
                sink(s, n);
        }
    }

    void line(const std::string& code) { mBody += "    " + code + "\n"; }

    void sink(const Scope& s, const GNode& n)
    {
        auto f = [&](const char* id) { return convert(input(s, n, id), SocketKind::Float); };
        auto v = [&](const char* id) { return convert(input(s, n, id), SocketKind::Vector); };
        auto mask = [&] {
            const std::string name = "m" + std::to_string(++mCounter);
            line("float " + name + " = clamp(" + f("mask") + ", 0.0, 1.0);");
            return name;
        };
        if (n.type == "PlumeSource" && mStage == Stage::Emit)
        {
            mAny = true;
            const std::string m = mask();
            const bool add = prop(n, "mode") == "add";
            const char* channels[][2] = {{"smoke", "x"}, {"temperature", "y"}, {"fuel", "z"}};
            for (const auto& [id, ch] : channels)
            {
                const std::string value = f(id), target = std::string("S.") + ch;
                line(add ? "if (solid < 0.5) " + target + " += (" + value + ") * " + m + " * dt;" : "if (solid < 0.5) " + target + " = max(" + target + ", (" + value + ") * " + m + ");");
            }
            if (prop(n, "useVelocity") == "true")
            {
                mVelocity = true;
                line("A += ((" + v("velocity") + ") - V.xyz) * " + m + " / max(dt, 1e-6);");
            }
        }
        else if (n.type == "PlumeForceField" && mStage == Stage::Forces)
        {
            mAny = mVelocity = true;
            const std::string m = mask();
            line("A += (" + v("acceleration") + ") * " + m + ";");
        }
        else if (n.type == "PlumeSolid" && mStage == Stage::Solids)
        {
            mAny = true;
            line("if ((" + f("mask") + ") >= 0.5) solid = 1.0;");
        }
        else if (n.type == "PlumeSet" && mStage == stageNamed(prop(n, "stage")))
        {
            mAny = true;
            const std::string m = mask(), grid = prop(n, "grid"), op = prop(n, "operation");
            if (grid == "velocity")
            {
                mVelocity = true;
                const std::string val = v("vector");
                const std::string target = op == "add" ? "V.xyz + (" + val + ")" : op == "multiply" ? "V.xyz * (" + val + ")" : "(" + val + ")";
                line("A += ((" + target + ") - V.xyz) * " + m + " / max(dt, 1e-6);");
                return;
            }
            const std::string target = grid == "custom" ? "C[" + std::to_string(customSlot(s, n, prop(n, "name"))) + "]"
                                                        : "S[" + std::to_string(channelOf(grid)) + "]";
            const std::string val = f("value");
            const std::string result = op == "add" ? target + " + (" + val + ") * dt" : op == "multiply" ? target + " * (" + val + ")" : "(" + val + ")";
            line(target + " = lerp(" + target + ", " + result + ", " + m + ");");
        }
        else if (n.type == "PlumeWrangle" && mStage == stageNamed(prop(n, "stage")))
        {
            mAny = mVelocity = true;
            const std::string fn = "wrangle" + std::to_string(++mCounter);
            std::string custom;
            for (int i = 0; i < kCustomGrids; ++i)
                custom += i < int(mProgram.custom.size()) && gn::validIdentifier(mProgram.custom[size_t(i)])
                              ? "#define " + mProgram.custom[size_t(i)] + " C[" + std::to_string(i) + "]\n"
                              : "";
            std::string undefine;
            for (const std::string& name : mProgram.custom)
                if (gn::validIdentifier(name))
                    undefine += "#undef " + name + "\n";
            mFunctions += "\n" + custom + "void " + fn +
                          "(float3 position, float a, float b, float3 vec, inout float density, inout float temperature, inout float fuel, inout float flame, "
                          "inout float3 velocity, inout float4 C, float time, float frame, float dt)\n{\n#line 1\n" +
                          prop(n, "code") + "\n}\n" + undefine;
            const std::string vel = "w" + std::to_string(++mCounter);
            line("float3 " + vel + " = V.xyz;");
            line(fn + "(P, " + f("a") + ", " + f("b") + ", " + v("vector") + ", S.x, S.y, S.z, S.w, " + vel + ", C, pTime(), pFrame(), dt);");
            line("A += (" + vel + " - V.xyz) / max(dt, 1e-6);");
        }
    }

    static int channelOf(const std::string& grid) { return grid == "temperature" ? 1 : grid == "fuel" ? 2 : grid == "flame" ? 3 : 0; }

    static Stage stageNamed(const std::string& name)
    {
        return name == "emit" ? Stage::Emit : name == "advect" ? Stage::Advect : name == "burn" ? Stage::Burn : name == "forces" ? Stage::Forces : Stage::Dissipate;
    }

    std::string slot(const glm::vec4& v)
    {
        mValues.values.push_back(v);
        return std::to_string(kHeaderSlots + int(mValues.values.size()) - 1);
    }

    /** A literal as a uniform, one per node input however many stages read it. */
    Expr literal(const std::string& key, SocketKind type, const json& j)
    {
        glm::vec4 v(0.0f);
        if (j.is_array())
            for (size_t i = 0; i < 3 && i < j.size(); ++i)
                v[int(i)] = j[i].is_number() ? j[i].get<float>() : 0.0f;
        else if (j.is_boolean())
            v.x = j.get<bool>() ? 1.0f : 0.0f;
        else if (j.is_number())
            v.x = j.get<float>();
        auto it = mLiterals.find(key);
        if (it == mLiterals.end())
            it = mLiterals.emplace(key, slot(v)).first;
        const std::string u = "gU[" + it->second + "]";
        return {type == SocketKind::Vector ? u + ".xyz" : type == SocketKind::Bool ? "(" + u + ".x > 0.0)" : u + ".x", type};
    }

    /** A node input: what is linked in, the implicit position, or its value. */
    Expr input(const Scope& s, const GNode& n, const char* id)
    {
        const gn::NodeDecl* d = gn::findDecl(n.type);
        if (!d)
            fail(s, n, "unknown node type " + n.type);
        const gn::Sockets sockets = d->socketsFor(*s.group, n);
        const int i = sockets.inputIndex(id);
        if (i < 0)
            return {"0.0", SocketKind::Float};
        const gn::SocketDecl& sock = sockets.inputs[size_t(i)];
        const std::vector<gn::GLink> links = s.group->linksInto(n.name, id);
        if (!links.empty())
        {
            const GNode* from = s.group->node(links.front().fromNode);
            if (!from)
                fail(s, n, "a wire into " + std::string(id) + " comes from nowhere");
            return {convert(output(s, *from, links.front().fromSocket), sock.type == SocketKind::Int ? SocketKind::Float : sock.type), sock.type == SocketKind::Int ? SocketKind::Float : sock.type};
        }
        if (sock.implicit == gn::Implicit::Position)
            return {"P", SocketKind::Vector};
        if (sock.type != SocketKind::Float && sock.type != SocketKind::Int && sock.type != SocketKind::Vector && sock.type != SocketKind::Bool)
            fail(s, n, "input " + std::string(id) + " isn't a number or a vector");
        const json value = n.values.contains(id) ? n.values[id] : sock.defaultValue;
        return literal(s.path + n.name + "." + id, sock.type == SocketKind::Int ? SocketKind::Float : sock.type, value);
    }

    Expr output(const Scope& s, const GNode& n, const std::string& id)
    {
        const std::string key = s.path + n.name + ":" + id;
        if (auto it = mMemo.find(key); it != mMemo.end())
            return it->second;
        if (!mVisiting.insert(key).second)
            fail(s, n, "the wires loop back into it");
        Expr e = expression(s, n, id);
        mVisiting.erase(key);
        // A custom grid or a field may change between sinks, so what reads them is worked out afresh: inputs are taken as
        // they were when the stage began.
        const std::string name = "v" + std::to_string(++mCounter);
        line(std::string(slangType(e.type)) + " " + name + " = " + e.code + ";");
        e.code = name;
        mMemo[key] = e;
        return e;
    }

    Expr expression(const Scope& s, const GNode& n, const std::string& id)
    {
        auto f = [&](const char* i) { return convert(input(s, n, i), SocketKind::Float); };
        auto v = [&](const char* i) { return convert(input(s, n, i), SocketKind::Vector); };
        auto b = [&](const char* i) { return convert(input(s, n, i), SocketKind::Bool); };
        const std::string& t = n.type;
        if (n.muted || t == "Reroute")
        {
            const gn::NodeDecl* d = gn::findDecl(t);
            const gn::Sockets sockets = d ? d->socketsFor(*s.group, n) : gn::Sockets{};
            for (const gn::SocketDecl& in : sockets.inputs)
                if (in.type != SocketKind::Geometry && in.type != SocketKind::String)
                    return input(s, n, in.id.c_str());
            return {"0.0", SocketKind::Float};
        }
        if (t == "GroupInput")
            return groupInput(s, n, id);
        if (t == gn::kGroupNodeDeclType)
        {
            Expr out{"0.0", SocketKind::Float};
            nested(s, n, [&](const Scope& inner) {
                if (const GNode* o = inner.group->firstOfType("GroupOutput"))
                    out = input(inner, *o, id.c_str());
            });
            return out;
        }
        if (t == "PlumeFields")
        {
            if (id == "position")
                return {"P", SocketKind::Vector};
            if (id == "velocity")
                return {"gArena[count + cell].xyz", SocketKind::Vector};
            if (id == "speed")
                return {"length(gArena[count + cell].xyz)", SocketKind::Float};
            if (id == "age")
                return {"pTime()", SocketKind::Float};
            return {"gArena[cell][" + std::to_string(channelOf(id)) + "]", SocketKind::Float};
        }
        if (t == "PlumeCustomGrid")
            return {"gArena[2u * count + cell][" + std::to_string(customSlot(s, n, prop(n, "name"))) + "]", SocketKind::Float};
        if (t == "PlumeSample")
        {
            const std::string grid = prop(n, "grid"), at = v("position");
            if (id == "gradient")
                return {"pGradient(" + blockOf(s, n, grid) + ", " + at + ")", SocketKind::Vector};
            if (id == "curl")
                return {"pCurl(" + at + ")", SocketKind::Vector};
            if (id == "velocity")
                return {"pAt(1, " + at + ").xyz", SocketKind::Vector};
            const std::string where = blockOf(s, n, grid);
            const size_t comma = where.find(',');
            return {"pAt(" + where.substr(0, comma) + ", " + at + ")[" + where.substr(comma + 2) + "]", SocketKind::Float};
        }
        if (t == "PlumeShape")
        {
            const std::string kind = prop(n, "shape"), q = "(" + v("position") + " - " + v("center") + ")";
            const std::string d = kind == "box"        ? "pBox(" + q + ", " + v("size") + " * 0.5)"
                                  : kind == "cylinder" ? "pCylinder(" + q + ", " + f("radius") + ", " + f("height") + ")"
                                                       : "(length(" + q + ") - " + f("radius") + ")";
            return id == "distance" ? Expr{d, SocketKind::Float} : Expr{"pSoft(" + d + ", " + f("softness") + ")", SocketKind::Float};
        }
        if (t == "PlumeMesh")
        {
            const std::string d = "pAt(3u, " + v("position") + ")[" + std::to_string(meshSlot(s, n)) + "]";
            return id == "distance" ? Expr{d, SocketKind::Float} : Expr{"pSoft(" + d + ", " + f("softness") + ")", SocketKind::Float};
        }
        if (t == "PlumeObject")
            return object(s, n, id);
        if (t == "PlumeCurve")
            return curve(s, n, f("value"));
        if (t == "PlumeCurlNoise")
            return {"pCurlNoise(" + v("position") + " * " + f("scale") + ", pTime() * " + f("speed") + ")", SocketKind::Vector};
        if (t == "Position")
            return {"P", SocketKind::Vector};
        if (t == "SceneTime")
            return {id == "frame" ? "pFrame()" : "pTime()", SocketKind::Float};
        if (t == "Value" || t == "Vector" || t == "Integer" || t == "Boolean")
            return input(s, n, "value");
        if (t == "Math")
            return {math(s, n), SocketKind::Float};
        if (t == "VectorMath")
            return vectorMath(s, n);
        if (t == "Compare")
        {
            const bool vec = prop(n, "dataType") == "vector";
            const std::string op = prop(n, "operation");
            const bool equal = op == "equal" || op == "notEqual";
            const std::string x = vec ? (equal ? "length(" + v("a") + " - " + v("b") + ")" : "length(" + v("a") + ")") : f("a");
            const std::string y = vec ? (equal ? std::string("0.0") : "length(" + v("b") + ")") : f("b");
            if (op == "equal")
                return {"(abs(" + x + " - " + y + ") <= " + f("epsilon") + ")", SocketKind::Bool};
            if (op == "notEqual")
                return {"(abs(" + x + " - " + y + ") > " + f("epsilon") + ")", SocketKind::Bool};
            const char* sym = op == "lessThan" ? "<" : op == "lessEqual" ? "<=" : op == "greaterEqual" ? ">=" : ">";
            return {"(" + x + " " + sym + " " + y + ")", SocketKind::Bool};
        }
        if (t == "BooleanMath")
        {
            const std::string op = prop(n, "operation"), x = b("a"), y = op == "not" ? "false" : b("b");
            const std::map<std::string, std::string> forms = {{"and", x + " && " + y},       {"or", x + " || " + y},     {"not", "!" + x},
                                                              {"nand", "!(" + x + " && " + y + ")"}, {"nor", "!(" + x + " || " + y + ")"}, {"xnor", x + " == " + y},
                                                              {"xor", x + " != " + y},       {"imply", "!" + x + " || " + y}};
            auto it = forms.find(op);
            return {"(" + (it != forms.end() ? it->second : x + " && !" + y) + ")", SocketKind::Bool};
        }
        if (t == "MapRange")
        {
            const std::string kind = prop(n, "interpolation");
            const char* k = kind == "stepped" ? "1" : kind == "smoothstep" ? "2" : kind == "smootherstep" ? "3" : "0";
            return {"mRange(" + f("value") + ", " + f("fromMin") + ", " + f("fromMax") + ", " + f("toMin") + ", " + f("toMax") + ", " + f("steps") + ", " + k + ", " +
                        (prop(n, "clamp") != "false" ? "true" : "false") + ")",
                    SocketKind::Float};
        }
        if (t == "Clamp")
            return {prop(n, "clampType") == "range" ? "min(max(" + f("value") + ", min(" + f("min") + ", " + f("max") + ")), max(" + f("min") + ", " + f("max") + "))"
                                                    : "min(max(" + f("value") + ", " + f("min") + "), " + f("max") + ")",
                    SocketKind::Float};
        if (t == "Mix")
        {
            const std::string kind = prop(n, "dataType");
            if (kind != "float" && kind != "vector")
                fail(s, n, "only float and vector mix here");
            const std::string k = prop(n, "clampFactor") != "false" ? "clamp(" + f("factor") + ", 0.0, 1.0)" : f("factor");
            return kind == "vector" ? Expr{"lerp(" + v("a") + ", " + v("b") + ", " + k + ")", SocketKind::Vector} : Expr{"lerp(" + f("a") + ", " + f("b") + ", " + k + ")", SocketKind::Float};
        }
        if (t == "Switch")
        {
            const std::string kind = prop(n, "type");
            if (kind == "vector")
                return {"(" + b("switch") + " ? " + v("true") + " : " + v("false") + ")", SocketKind::Vector};
            if (kind == "bool")
                return {"(" + b("switch") + " ? " + b("true") + " : " + b("false") + ")", SocketKind::Bool};
            if (kind == "float" || kind == "int")
                return {"(" + b("switch") + " ? " + f("true") + " : " + f("false") + ")", SocketKind::Float};
            fail(s, n, "it switches numbers and vectors here");
        }
        if (t == "CombineXYZ")
            return {"float3(" + f("x") + ", " + f("y") + ", " + f("z") + ")", SocketKind::Vector};
        if (t == "SeparateXYZ")
            return {"(" + v("vector") + ")." + id, SocketKind::Float};
        if (t == "NoiseTexture")
        {
            const std::string dims = prop(n, "dimensions");
            const std::string scale = f("scale");
            const std::string rest = f("detail") + ", " + f("roughness") + ", " + f("lacunarity") + ", " + f("distortion") + ")";
            const auto channels = [&](const std::string& fn, const std::string& type, const std::string& at) -> Expr {
                if (id == "fac")
                    return {fn + "(" + at + ", " + rest, SocketKind::Float};
                const std::string tail = type == "float4" ? ", 0.0)" : ")";
                std::string out = "float3(";
                for (const char* shift : {"0.0, 0.0, 0.0", "31.7, 5.1, 9.3", "63.4, 17.9, 71.3"})
                    out += std::string(out.back() == '(' ? "" : ", ") + fn + "(" + at + " + " + type + "(" + shift + tail + ", " + rest;
                return {out + ")", SocketKind::Vector};
            };
            if (dims == "4D")
                return channels("pFbm4", "float4", "(float4(" + v("vector") + ", " + f("w") + ") * " + scale + ")");
            const std::string p = dims == "1D" ? "float3(" + f("w") + " * " + scale + ", 0.0, 0.0)"
                                  : dims == "2D" ? "float3((" + v("vector") + ").xy * " + scale + ", 0.0)" : "(" + v("vector") + " * " + scale + ")";
            return channels("pFbm", "float3", p);
        }
        if (t == "VoronoiTexture")
            return voronoi(s, n, id);
        fail(s, n, "a Plume graph can't run " + t);
    }

    Expr voronoi(const Scope& s, const GNode& n, const std::string& id)
    {
        auto f = [&](const char* i) { return convert(input(s, n, i), SocketKind::Float); };
        const std::string dims = prop(n, "dimensions"), feature = prop(n, "feature"), metric = prop(n, "distance"), key = s.path + n.name + ":voronoi";
        std::string& cells = mVoronoi[key];
        if (cells.empty() || !mMemo.contains(key))
        {
            const std::string scale = f("scale");
            const auto vec = [&] { return convert(input(s, n, "vector"), SocketKind::Vector); };
            const std::string at = dims == "1D"   ? "float4(" + f("w") + ", 0.0, 0.0, 0.0)"
                                   : dims == "2D" ? "float4((" + vec() + ").xy, 0.0, 0.0)"
                                   : dims == "4D" ? "float4(" + vec() + ", " + f("w") + ")" : "float4(" + vec() + ", 0.0)";
            const char* code = feature == "f2" ? "1" : feature == "smoothF1" ? "2" : feature == "distanceToEdge" ? "3" : feature == "nSphereRadius" ? "4" : "0";
            const char* measure = metric == "manhattan" ? "1" : metric == "chebyshev" ? "2" : metric == "minkowski" ? "3" : "0";
            const bool normalized = prop(n, "normalize") == "true";
            std::string call = "PVoronoi $ = pVoronoi(" + at + " * " + scale + ", " + dims.substr(0, 1) + ", " + code + ", " + measure + ", " + (normalized ? "true" : "false");
            for (const char* i : {"detail", "roughness", "lacunarity", "smoothness", "exponent", "randomness"})
                call += ", " + f(i);
            cells = "cells" + std::to_string(++mCounter);
            call.replace(call.find('$'), 1, cells);
            line(call + ", " + scale + ");");
            mMemo[key] = {cells, SocketKind::Float};
        }
        if (id == "position")
            return {cells + ".position.xyz", SocketKind::Vector};
        if (id == "w")
            return {dims == "1D" ? cells + ".position.x" : cells + ".position.w", SocketKind::Float};
        return id == "color" ? Expr{cells + ".color", SocketKind::Vector} : Expr{cells + ".distance", SocketKind::Float};
    }

    std::string blockOf(const Scope& s, const GNode& n, const std::string& grid)
    {
        if (grid == "custom")
            return "2, " + std::to_string(customSlot(s, n, prop(n, "name")));
        return "0, " + std::to_string(channelOf(grid));
    }

    Expr groupInput(const Scope& s, const GNode& n, const std::string& id)
    {
        const gn::GInput* in = s.group->input(id);
        if (!in)
            fail(s, n, "no input named " + id);
        if (s.call)
            return input(*s.parent, *s.call, id.c_str());
        json value = in->defaultValue;
        if (mDomain)
            if (const int a = mDomain->type().attrIndex(id); a >= 0)
            {
                const scene::PlugType type = mDomain->type().attrs[size_t(a)].type;
                if (type == scene::PlugType::Float)
                    value = mDomain->as<double>(a);
                else if (type == scene::PlugType::Int || type == scene::PlugType::Enum)
                    value = mDomain->as<int64_t>(a);
                else if (type == scene::PlugType::Bool)
                    value = mDomain->as<bool>(a);
                else if (type == scene::PlugType::Vec3)
                {
                    const glm::dvec3 x = mDomain->as<glm::dvec3>(a);
                    value = json::array({x.x, x.y, x.z});
                }
            }
        if (in->type != SocketKind::Float && in->type != SocketKind::Int && in->type != SocketKind::Bool && in->type != SocketKind::Vector)
            fail(s, n, "input " + id + " isn't a number or a vector");
        return literal("input." + id, in->type == SocketKind::Int ? SocketKind::Float : in->type, value);
    }

    /** A scene object's frame: the point in its space, and its centre in the domain's. */
    Expr object(const Scope& s, const GNode& n, const std::string& id)
    {
        const std::string name = prop(n, "object");
        const scene::Node* o = name.empty() ? nullptr : mG.find(name);
        if (!o || !o->type().isA("transform"))
            fail(s, n, "no object named '" + name + "'");
        const std::string key = s.path + n.name + ".object";
        auto it = mLiterals.find(key);
        if (it == mLiterals.end())
        {
            const glm::dmat4 domain = mDomain ? mDomain->as<glm::dmat4>(scene::Transform::kWorldMatrix) : glm::dmat4(1.0);
            const glm::dmat4 toDomain = glm::inverse(domain) * o->as<glm::dmat4>(scene::Transform::kWorldMatrix), toObject = glm::inverse(toDomain);
            std::string first;
            for (int r = 0; r < 3; ++r)
            {
                const std::string at = slot(glm::vec4(glm::dvec4(toObject[0][r], toObject[1][r], toObject[2][r], toObject[3][r])));
                if (r == 0)
                    first = at;
            }
            slot(glm::vec4(glm::vec3(toDomain[3]), 0.0f));
            it = mLiterals.emplace(key, first).first;
        }
        const int base = std::stoi(it->second);
        if (id == "center")
            return {"gU[" + std::to_string(base + 3) + "].xyz", SocketKind::Vector};
        std::string rows;
        for (int r = 0; r < 3; ++r)
            rows += (r ? ", " : "") + ("dot(gU[" + std::to_string(base + r) + "], float4(" + convert(input(s, n, "position"), SocketKind::Vector) + ", 1.0))");
        return {"float3(" + rows + ")", SocketKind::Vector};
    }

    Expr curve(const Scope& s, const GNode& n, const std::string& x)
    {
        const std::string key = s.path + n.name + ".curve";
        auto it = mLiterals.find(key);
        if (it == mLiterals.end())
        {
            std::vector<glm::vec2> pts;
            std::string text = prop(n, "points");
            std::replace(text.begin(), text.end(), ',', ' ');
            std::istringstream in(text);
            for (glm::vec2 p; in >> p.x >> p.y;)
                pts.push_back(p);
            std::sort(pts.begin(), pts.end(), [](const glm::vec2& a, const glm::vec2& b) { return a.x < b.x; });
            if (pts.empty())
                fail(s, n, "the curve has no points");
            auto at = [&](float t) {
                if (t <= pts.front().x)
                    return pts.front().y;
                for (size_t i = 1; i < pts.size(); ++i)
                    if (t <= pts[i].x)
                    {
                        const float span = pts[i].x - pts[i - 1].x;
                        float k = span > 0.0f ? (t - pts[i - 1].x) / span : 1.0f;
                        if (prop(n, "interpolation") == "smooth")
                            k = k * k * (3.0f - 2.0f * k);
                        return glm::mix(pts[i - 1].y, pts[i].y, k);
                    }
                return pts.back().y;
            };
            std::string first;
            for (int k = 0; k < 8; ++k)
            {
                const std::string here = slot({at((k * 4) / 31.0f), at((k * 4 + 1) / 31.0f), at((k * 4 + 2) / 31.0f), at((k * 4 + 3) / 31.0f)});
                if (k == 0)
                    first = here;
            }
            it = mLiterals.emplace(key, first).first;
        }
        return {"pCurve(" + it->second + "u, " + x + ")", SocketKind::Float};
    }

    std::string math(const Scope& s, const GNode& n)
    {
        const std::string op = prop(n, "operation");
        auto f = [&](const char* i) { return "(" + convert(input(s, n, i), SocketKind::Float) + ")"; };
        const std::map<std::string, std::string> forms = {
            {"add", "$a + $b"}, {"subtract", "$a - $b"}, {"multiply", "$a * $b"}, {"divide", "mDiv($a, $b)"}, {"multiplyAdd", "$a * $b + $c"},
            {"power", "mPow($a, $b)"}, {"logarithm", "mLog($a, $b)"}, {"sqrt", "sqrt(max($a, 0.0))"}, {"inverseSqrt", "($a > 0.0 ? 1.0 / sqrt($a) : 0.0)"},
            {"absolute", "abs($a)"}, {"exponent", "exp($a)"}, {"minimum", "min($a, $b)"}, {"maximum", "max($a, $b)"}, {"lessThan", "($a < $b ? 1.0 : 0.0)"},
            {"greaterThan", "($a > $b ? 1.0 : 0.0)"}, {"step", "($a >= $b ? 1.0 : 0.0)"}, {"smoothStep", "mSmoothStep($a, $b, $c)"}, {"sign", "sign($a)"},
            {"compare", "(abs($a - $b) <= max($c, 1e-5) ? 1.0 : 0.0)"}, {"smoothMin", "mSmoothMin($a, $b, $c)"}, {"smoothMax", "(-mSmoothMin(-$a, -$b, $c))"},
            {"round", "floor($a + 0.5)"}, {"floor", "floor($a)"}, {"ceil", "ceil($a)"}, {"truncate", "trunc($a)"}, {"fraction", "($a - floor($a))"},
            {"modulo", "mFmod($a, $b)"}, {"flooredModulo", "mFloorMod($a, $b)"}, {"wrap", "mWrap($a, $b, $c)"}, {"snap", "mSnap($a, $b)"}, {"pingpong", "mPing($a, $b)"},
            {"sine", "sin($a)"}, {"cosine", "cos($a)"}, {"tangent", "tan($a)"}, {"arcsine", "asin(clamp($a, -1.0, 1.0))"}, {"arccosine", "acos(clamp($a, -1.0, 1.0))"},
            {"arctangent", "atan($a)"}, {"arctan2", "atan2($a, $b)"}, {"sinh", "sinh($a)"}, {"cosh", "cosh($a)"}, {"tanh", "tanh($a)"},
            {"radians", "($a * 0.017453292)"}, {"degrees", "($a * 57.29577951)"}};
        auto it = forms.find(op);
        if (it == forms.end())
            fail(s, n, "a Plume graph can't run the " + op + " operation");
        std::string code = fill(it->second, f);
        return prop(n, "clamp") == "true" ? "clamp(" + code + ", 0.0, 1.0)" : "(" + code + ")";
    }

    template <class F> static std::string fill(std::string form, F&& f)
    {
        for (const char* id : {"a", "b", "c"})
        {
            const std::string key = std::string("$") + id;
            if (form.find(key) == std::string::npos)
                continue;
            const std::string value = f(id);
            for (size_t at = 0; (at = form.find(key, at)) != std::string::npos; at += value.size())
                form.replace(at, 2, value);
        }
        return form;
    }

    Expr vectorMath(const Scope& s, const GNode& n)
    {
        const std::string op = prop(n, "operation");
        auto v = [&](const char* i) { return "(" + convert(input(s, n, i), SocketKind::Vector) + ")"; };
        auto each = [](const char* fn, const char* args) {
            std::string out = "float3(";
            for (const char* ch : {".x", ".y", ".z"})
            {
                std::string a = args;
                for (size_t at = 0; (at = a.find('$', at)) != std::string::npos; at += 4)
                    a.insert(at + 2, ch);
                out += std::string(ch[1] == 'x' ? "" : ", ") + fn + "(" + a + ")";
            }
            return out + ")";
        };
        const std::map<std::string, std::string> vectors = {
            {"add", "$a + $b"}, {"subtract", "$a - $b"}, {"multiply", "$a * $b"}, {"divide", "mDiv3($a, $b)"}, {"multiplyAdd", "$a * $b + $c"}, {"cross", "cross($a, $b)"},
            {"project", "mProject($a, $b)"}, {"reflect", "mReflect($a, $b)"}, {"faceforward", "(dot($c, $b) < 0.0 ? $a : -$a)"}, {"normalize", "mNormal($a)"},
            {"absolute", "abs($a)"}, {"minimum", "min($a, $b)"}, {"maximum", "max($a, $b)"}, {"floor", "floor($a)"}, {"ceil", "ceil($a)"}, {"fraction", "($a - floor($a))"},
            {"modulo", each("mFloorMod", "$a, $b")}, {"wrap", each("mWrap", "$a, $b, $c")}, {"snap", each("mSnap", "$a, $b")}, {"sine", "sin($a)"}, {"cosine", "cos($a)"},
            {"tangent", "tan($a)"}};
        const std::map<std::string, std::string> scalars = {{"dot", "dot($a, $b)"}, {"distance", "length($a - $b)"}, {"length", "length($a)"}};
        if (op == "scale")
            return {"(" + v("a") + " * (" + convert(input(s, n, "scale"), SocketKind::Float) + "))", SocketKind::Vector};
        if (auto it = scalars.find(op); it != scalars.end())
            return {"(" + fill(it->second, v) + ")", SocketKind::Float};
        auto it = vectors.find(op);
        if (it == vectors.end())
            fail(s, n, "a Plume graph can't run the " + op + " operation");
        return {"(" + fill(it->second, v) + ")", SocketKind::Vector};
    }

    scene::Graph& mG;
    const scene::Node* mDomain;
    Program& mProgram;
    ProgramValues& mValues;
    Stage mStage = Stage::Emit;
    std::string mBody, mFunctions;
    bool mAny = false, mVelocity = false;
    int mCounter = 0;
    std::map<std::string, Expr> mMemo;
    std::map<std::string, std::string> mLiterals, mVoronoi;
    std::map<std::string, std::unique_ptr<Group>> mGroups;
    std::set<std::string> mVisiting;
};
} // namespace

bool Program::empty() const
{
    return std::all_of(stages.begin(), stages.end(), [](const StageCode& s) { return s.source.empty(); });
}

std::shared_ptr<const Program> compileGraph(scene::Graph& g, const Group& group, const scene::Node* domain, ProgramValues& values)
{
    auto program = std::make_shared<Program>();
    values = {};
    Compiler(g, domain, *program, values).run(group);
    return program;
}

std::vector<glm::vec4> uniformsOf(const ProgramValues& v, const Params& p, double seconds, double dt)
{
    std::vector<glm::vec4> u{glm::vec4(glm::vec3(p.dims), float(p.voxel)), glm::vec4(glm::vec3(p.origin), float(dt)), glm::vec4(float(seconds), float(v.frame), 0.0f, 0.0f)};
    u.insert(u.end(), v.values.begin(), v.values.end());
    return u;
}

void runStageCpu(const Program& program, const ProgramValues& values, Stage stage, const Params& p, State& s, double dt)
{
    const StageCode& code = program.stages[size_t(stage)];
    if (code.source.empty())
        return;
    LILA_ZONE_N("Plume graph stage");
    std::string err;
    const auto kernel = tex::slangrt::cpuKernel(code.source, code.hash, &err);
    if (!kernel)
        throw std::runtime_error("the graph didn't compile: " + err);
    const size_t n = s.density.size();
    std::vector<glm::vec4> arena(n * 3, glm::vec4(0.0f)), out(n * 3, glm::vec4(0.0f));
    if (values.meshField && values.meshField->size() == n)
        arena.insert(arena.end(), values.meshField->begin(), values.meshField->end());
    else if (!program.meshes.empty())
        throw std::runtime_error("the graph's mesh distances are missing");
    const std::vector<glm::vec3> velocity = s.cellVelocity();
    s.custom.resize(program.custom.size());
    for (std::vector<float>& grid : s.custom)
        grid.resize(n, 0.0f);
    tbb::parallel_for(size_t(0), n, [&](size_t i) {
        arena[i] = {s.density[i], s.temperature[i], s.fuel[i], s.flame[i]};
        arena[n + i] = glm::vec4(velocity[i], s.solid[i] ? 1.0f : 0.0f);
        for (size_t c = 0; c < s.custom.size(); ++c)
            arena[2 * n + i][int(c)] = s.custom[c][i];
    });
    const std::vector<glm::vec4> u = uniformsOf(values, p, s.seconds, dt);
    const tex::slangrt::PassHeader header{};
    const tex::slangrt::PassHeader* headerPtr = &header;
    const tex::slangrt::BufferView uv{u.data(), u.size()}, av{arena.data(), arena.size()}, ov{out.data(), out.size()};
    std::vector<uint8_t> globals(kernel->globalsSize, 0);
    std::memcpy(&globals[kernel->offPass], &headerPtr, sizeof headerPtr);
    std::memcpy(&globals[kernel->offU], &uv, sizeof uv);
    if (kernel->offArena != SIZE_MAX)
        std::memcpy(&globals[kernel->offArena], &av, sizeof av);
    std::memcpy(&globals[kernel->offOut], &ov, sizeof ov);
    const uint32_t groups = uint32_t((n + 63) / 64), rows = (groups + 255) / 256;
    tbb::parallel_for(uint32_t(0), rows, [&](uint32_t r) {
        // The kernel takes 65535 groups a row; each task runs 256 of them.
        uint32_t first = r * 256;
        const uint32_t last = std::min(first + 256, groups);
        std::vector<uint8_t> local = globals;
        while (first < last)
        {
            const uint32_t y = first / 65535, x = first % 65535, count = std::min(last - first, 65535 - x);
            tex::slangrt::Varying v{{x, y, 0}, {x + count, y + 1, 1}};
            kernel->fn(&v, nullptr, local.data());
            first += count;
        }
    });
    std::vector<glm::vec3> accel(code.writesVelocity ? n : 0);
    tbb::parallel_for(size_t(0), n, [&](size_t i) {
        s.solid[i] = out[n + i].w >= 0.5f;
        const float keep = s.solid[i] ? 0.0f : 1.0f;
        s.density[i] = out[i].x * keep;
        s.temperature[i] = out[i].y * keep;
        s.fuel[i] = out[i].z * keep;
        s.flame[i] = out[i].w * keep;
        for (size_t c = 0; c < s.custom.size(); ++c)
            s.custom[c][i] = out[2 * n + i][int(c)];
        if (code.writesVelocity)
            accel[i] = glm::vec3(out[n + i]);
    });
    if (code.writesVelocity)
        stages::accelerate(s, accel, dt);
}

std::string stageSpirvFile(const StageCode& code)
{
    const std::filesystem::path file = paths::userConfigDir() / "cache" / "plume" / std::format("{:016x}.spv", code.hash);
    std::error_code ec;
    if (!std::filesystem::exists(file, ec))
    {
        std::string err;
        const std::vector<uint32_t> words = tex::slangrt::spirv(code.source, &err);
        if (words.empty())
            throw std::runtime_error("the graph didn't compile: " + err);
        std::filesystem::create_directories(file.parent_path(), ec);
        std::filesystem::path part = file;
        part += ".part";
        {
            std::ofstream out(part, std::ios::binary);
            out.write(reinterpret_cast<const char*>(words.data()), std::streamsize(words.size() * 4));
            if (!out)
                throw std::runtime_error("can't write " + paths::toUtf8(part));
        }
        std::filesystem::rename(part, file, ec);
    }
    return paths::toUtf8(file);
}
} // namespace plume
