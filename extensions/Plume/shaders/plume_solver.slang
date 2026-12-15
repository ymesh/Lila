// Plume's gas solver on the GPU: the same steps as Solver.cpp (emit, advect, burn, forces, project by multigrid,
// dissipate) over the same grids. SolverGpu.cpp drives it; field layouts match State.

static const float kVorticityGain = 4.0;

struct EmitterG
{
    float4 rows[3];    // domain to shape space, affine rows
    float4 sdfRows[3]; // shape space to sdf voxels, affine rows
    float4 shape;      // x shape, y radius, z height, w scale
    float4 size;       // xyz box size, w add (1) or set (0)
    float4 values;     // smoke, fuel, temperature, strength
    float4 velocity;   // xyz domain space, w normal speed
    float4 centre;     // xyz shape centre in domain space, w drives velocity (1)
    float4 noise;      // amount, scale, time * speed, unused
    int4 sdfDims;      // xyz, w point count
    uint4 seed;        // x low, y high
    float* sdf;
    float* points;     // xyz per point, domain space
};

struct ColliderG
{
    float4 rows[3];
    float4 sdfRows[3];
    float4 shape;
    float4 size;
    int4 sdfDims;
    float* sdf;
    float* points;
};

struct ForceG
{
    float4 centre; // xyz, w kind
    float4 axis;   // xyz, w strength
    float4 params; // radius, falloff, noise scale, unused
    uint4 seed;    // x low, y high
};

struct Scene
{
    float* density;
    float* temperature;
    float* fuel;
    float* flame;
    float* u;
    float* v;
    float* w;
    uint* solid;
    float* accel; // xyz per cell
    float* curl;  // xyz per cell
    float* curlLen;
    float* expansion;
    EmitterG* emitters;
    ColliderG* colliders;
    ForceG* forces;
    float* cellVel; // xyz per cell, for readback
    float* custom[4]; // a graph's own grids
    int4 dims;       // xyz, w unused
    float4 origin;   // xyz domain corner, w voxel
    float4 up;       // xyz, w dt
    float4 wind;     // xyz, w blend this step
    float4 p0;       // buoyancy, smoke weight, vorticity, turbulence
    float4 p1;       // turbulence scale, turbulence time, seconds, ignition
    float4 p2;       // burn keep, burn heat, burn smoke, expansion
    float4 p3;       // flame gain, 1/dt, unused, unused
    float4 decay;    // smoke, temperature, flame, fuel keep factors
    float4 decay2;   // velocity keep, closed floor, closed sides, MacCormack
    uint4 counts;    // emitters, colliders, forces, unused
    uint4 seed;      // x low, y high of the domain seed
    float4 colliderVel;
};

struct Push
{
    Scene* scene;
    float* a;
    float* b;
    float* c;
    float* d;
    uint64_t pad0;
    int4 n;  // field or level dims, or box size
    int4 lo; // box corner, or flags
    float4 f;
    uint4 k;
};

[[vk::push_constant]] Push pc;

// Helpers -----------------------------------------------------------------------------------------------------------

uint cellIndex(int3 c, int3 n) { return uint(c.x + n.x * (c.y + n.y * c.z)); }
uint uIndex(int3 d, int i, int j, int k) { return uint(i + (d.x + 1) * (j + d.y * k)); }
uint vIndex(int3 d, int i, int j, int k) { return uint(i + d.x * (j + (d.y + 1) * k)); }
uint wIndex(int3 d, int i, int j, int k) { return uint(i + d.x * (j + d.y * k)); }

float3 cellCentre(Scene* s, int3 c) { return s->origin.xyz + (float3(c) + 0.5) * s->origin.w; }

float3 affine(float4 rows[3], float3 p)
{
    float4 h = float4(p, 1.0);
    return float3(dot(rows[0], h), dot(rows[1], h), dot(rows[2], h));
}

/** Trilinear at grid position g of a field whose sample (0,0,0) sits at offset; clamped, or 0 past the edge. */
float sampleField(float* data, int3 n, float3 offset, float3 g, bool zeroOutside, out float lo, out float hi)
{
    float3 x = g - offset;
    if (zeroOutside && (any(x < -0.5) || any(x > float3(n) - 0.5)))
    {
        lo = 0.0;
        hi = 0.0;
        return 0.0;
    }
    x = clamp(x, float3(0.0), float3(n - 1));
    int3 b = min(int3(floor(x)), max(n - 2, int3(0)));
    float3 f = x - float3(b);
    float sum = 0.0;
    lo = 1e30;
    hi = -1e30;
    for (int c = 0; c < 8; ++c)
    {
        int3 o = min(b + int3(c & 1, (c >> 1) & 1, (c >> 2) & 1), n - 1);
        float wgt = ((c & 1) != 0 ? f.x : 1.0 - f.x) * ((c & 2) != 0 ? f.y : 1.0 - f.y) * ((c & 4) != 0 ? f.z : 1.0 - f.z);
        float val = data[cellIndex(o, n)];
        sum += val * wgt;
        lo = min(lo, val);
        hi = max(hi, val);
    }
    return sum;
}

float sampleSimple(float* data, int3 n, float3 offset, float3 g, bool zeroOutside)
{
    float lo, hi;
    return sampleField(data, n, offset, g, zeroOutside, lo, hi);
}

float3 velocityAt(Scene* s, float3 g)
{
    int3 d = s->dims.xyz;
    return float3(sampleSimple(s->u, d + int3(1, 0, 0), float3(0.0, 0.5, 0.5), g, false),
                  sampleSimple(s->v, d + int3(0, 1, 0), float3(0.5, 0.0, 0.5), g, false),
                  sampleSimple(s->w, d + int3(0, 0, 1), float3(0.5, 0.5, 0.0), g, false));
}

float3 traceBack(Scene* s, float3 g, float dt)
{
    float inv = 1.0 / s->origin.w;
    float3 v0 = velocityAt(s, g);
    float3 mid = g - 0.5 * dt * inv * v0;
    return g - dt * inv * velocityAt(s, mid);
}

bool insideBy(float3 g, int3 d, float margin) { return all(g >= margin) && all(g <= float3(d) - margin); }

/** The share of velocity kept near an open face: 1 from four cells in. */
float sponge(Scene* s, int3 c)
{
    int3 d = s->dims.xyz;
    c = min(c, d - 1);
    int open = d.y - 1 - c.y;
    if (s->decay2.y < 0.5)
        open = min(open, c.y);
    if (s->decay2.z < 0.5)
        open = min(open, min(min(c.x, c.z), min(d.x - 1 - c.x, d.z - 1 - c.z)));
    return 1.0 - 0.2 * clamp(1.0 - float(open) / 4.0, 0.0, 1.0);
}

uint64_t mix64(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

float smootherstep(float t) { return t * t * t * (t * (t * 6.0 - 15.0) + 10.0); }

static const float3 kGrads[12] = { float3(1, 1, 0), float3(-1, 1, 0), float3(1, -1, 0), float3(-1, -1, 0), float3(1, 0, 1), float3(-1, 0, 1),
                                   float3(1, 0, -1), float3(-1, 0, -1), float3(0, 1, 1), float3(0, -1, 1), float3(0, 1, -1), float3(0, -1, -1) };

/** Solver.cpp's gradientNoise, bit for bit in its hashing. */
float gradientNoise(uint64_t seed, float3 p)
{
    int3 b = int3(floor(p));
    float3 f = p - float3(b);
    float3 sm = float3(smootherstep(f.x), smootherstep(f.y), smootherstep(f.z));
    float corners[8];
    for (int c = 0; c < 8; ++c)
    {
        int3 o = b + int3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        uint64_t xy = uint64_t(uint(o.x)) | (uint64_t(uint(o.y)) << 32);
        uint64_t h = mix64(seed ^ mix64(xy) ^ mix64(uint64_t(uint(o.z)) * 0x9e3779b97f4a7c15ull));
        corners[c] = dot(kGrads[uint(h % 12ull)], f - float3(c & 1, (c >> 1) & 1, (c >> 2) & 1));
    }
    float x00 = lerp(corners[0], corners[1], sm.x), x10 = lerp(corners[2], corners[3], sm.x);
    float x01 = lerp(corners[4], corners[5], sm.x), x11 = lerp(corners[6], corners[7], sm.x);
    return clamp(lerp(lerp(x00, x10, sm.y), lerp(x01, x11, sm.y), sm.z) * 1.1, -1.0, 1.0);
}

uint64_t seed64(uint4 s) { return uint64_t(s.x) | (uint64_t(s.y) << 32); }

float3 curlNoise(uint64_t seed, float3 p, float scale, float time)
{
    float3 q = p / max(scale, 1e-3) + float3(0.0, -time, 0.0);
    const float e = 0.05;
    float3 dx = float3(e, 0, 0), dy = float3(0, e, 0), dz = float3(0, 0, e);
    uint64_t s0 = seed * 3ull, s1 = seed * 3ull + 1ull, s2 = seed * 3ull + 2ull;
    float3 o1 = float3(31.7), o2 = float3(63.4);
    float d1y = gradientNoise(s0, q + dy) - gradientNoise(s0, q - dy), d1z = gradientNoise(s0, q + dz) - gradientNoise(s0, q - dz);
    float d2x = gradientNoise(s1, q + o1 + dx) - gradientNoise(s1, q + o1 - dx), d2z = gradientNoise(s1, q + o1 + dz) - gradientNoise(s1, q + o1 - dz);
    float d3x = gradientNoise(s2, q + o2 + dx) - gradientNoise(s2, q + o2 - dx), d3y = gradientNoise(s2, q + o2 + dy) - gradientNoise(s2, q + o2 - dy);
    return float3(d3y - d2z, d1z - d3x, d2x - d1y) / (2.0 * e);
}

float sdfSample(float* sdf, int3 dims, float4 rows[3], float3 local)
{
    float3 x = affine(rows, local);
    float3 c = clamp(x, float3(0.0), float3(dims - 1));
    float extra = 0.0;
    if (any(x != c))
    {
        // Outside the grid: the edge value plus the distance to it, in shape units (rows' scale undone roughly).
        float scale = length(rows[0].xyz);
        extra = length(x - c) / max(scale, 1e-9);
    }
    return sampleSimple(sdf, dims, float3(0.0), c, false) + extra;
}

float boxDistance(float3 q, float3 half)
{
    float3 d = abs(q) - half;
    return length(max(d, float3(0.0))) + min(max(max(d.x, d.y), d.z), 0.0);
}

/** Shape coverage of a domain point, as Solver.cpp's coverage(). */
float coverageOf(float4 rows[3], float4 sdfRows[3], float4 shape, float3 size, int4 sdfDims, float* sdf, float* points, float3 p, float voxel)
{
    uint kind = uint(shape.x + 0.5);
    float radius = shape.y, height = shape.z, scale = shape.w;
    float d = 1e30;
    if (kind == 5)
    {
        for (int i = 0; i < sdfDims.w; ++i)
        {
            float3 q = float3(points[i * 3], points[i * 3 + 1], points[i * 3 + 2]);
            d = min(d, length(p - q) - radius);
        }
    }
    else
    {
        float3 q = affine(rows, p);
        if (kind == 0)
            d = (length(q) - radius) * scale;
        else if (kind == 1)
            d = boxDistance(q, size * 0.5) * scale;
        else if (kind == 2)
        {
            float2 e = float2(length(q.xz) - radius, abs(q.y) - height * 0.5);
            d = (min(max(e.x, e.y), 0.0) + length(max(e, float2(0.0)))) * scale;
        }
        else if (kind == 3 && sdf != nullptr)
            d = sdfSample(sdf, sdfDims.xyz, sdfRows, q) * scale;
        else if (kind == 4 && sdf != nullptr)
            d = abs(sdfSample(sdf, sdfDims.xyz, sdfRows, q)) * scale - radius;
    }
    return clamp(0.5 - d / voxel, 0.0, 1.0);
}

bool isSolid(Scene* s, int3 c) { return s->solid[cellIndex(c, s->dims.xyz)] != 0; }

// Solids and emission ----------------------------------------------------------------------------------------------

[shader("compute")]
[numthreads(4, 4, 4)]
void markSolidsCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 c = int3(tid);
    if (any(c >= s->dims.xyz))
        return;
    uint idx = cellIndex(c, s->dims.xyz);
    uint solid = 0;
    float3 p = cellCentre(s, c);
    for (uint i = 0; i < s->counts.y && solid == 0; ++i)
    {
        ColliderG* col = s->colliders + i;
        if (coverageOf(col->rows, col->sdfRows, col->shape, col->size.xyz, col->sdfDims, col->sdf, col->points, p, s->origin.w) >= 0.5)
            solid = 1;
    }
    s->solid[idx] = solid;
    if (solid != 0)
    {
        s->density[idx] = 0.0;
        s->temperature[idx] = 0.0;
        s->fuel[idx] = 0.0;
        s->flame[idx] = 0.0;
    }
}

float emitWeight(Scene* s, EmitterG* e, int3 c)
{
    float3 p = cellCentre(s, c);
    float cov = coverageOf(e->rows, e->sdfRows, e->shape, e->size.xyz, e->sdfDims, e->sdf, e->points, p, s->origin.w);
    if (cov <= 0.0)
        return 0.0;
    if (e->noise.x > 0.0)
    {
        float t = e->noise.z;
        float3 q = p / max(e->noise.y, 1e-3) + float3(0.0, -t, t * 0.37);
        float nz = 0.5 + 0.5 * gradientNoise(seed64(e->seed), q);
        cov *= clamp((nz - e->noise.x * 0.6) / max(1.0 - e->noise.x * 0.6, 0.05), 0.0, 1.0);
    }
    return cov * e->values.w;
}

/** Emitter k.x over the box lo .. lo + n. */
[shader("compute")]
[numthreads(4, 4, 4)]
void emitCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    if (any(int3(tid) >= pc.n.xyz))
        return;
    int3 c = pc.lo.xyz + int3(tid);
    uint idx = cellIndex(c, s->dims.xyz);
    if (s->solid[idx] != 0)
        return;
    EmitterG* e = s->emitters + pc.k.x;
    float wgt = emitWeight(s, e, c);
    if (wgt <= 0.0)
        return;
    float dt = s->up.w;
    if (e->size.w > 0.5)
    {
        s->density[idx] += e->values.x * wgt * dt;
        s->fuel[idx] += e->values.y * wgt * dt;
        s->temperature[idx] += e->values.z * wgt * dt;
    }
    else
    {
        s->density[idx] = max(s->density[idx], e->values.x * wgt);
        s->fuel[idx] = max(s->fuel[idx], e->values.y * wgt);
        s->temperature[idx] = max(s->temperature[idx], e->values.z * wgt);
    }
}

/** The emitter's velocity onto the faces of its box (each cell its low faces, the box's last row its high ones too). */
[shader("compute")]
[numthreads(4, 4, 4)]
void emitVelocityCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    if (any(int3(tid) >= pc.n.xyz))
        return;
    int3 c = pc.lo.xyz + int3(tid);
    int3 d = s->dims.xyz;
    if (s->solid[cellIndex(c, d)] != 0)
        return;
    EmitterG* e = s->emitters + pc.k.x;
    float wgt = min(emitWeight(s, e, c), 1.0);
    if (wgt <= 0.0)
        return;
    float3 pos = cellCentre(s, c);
    float3 t = e->velocity.xyz;
    if (e->velocity.w != 0.0)
    {
        float3 from = e->centre.xyz;
        if (uint(e->shape.x + 0.5) == 5)
        {
            float best = 1e30;
            for (int i = 0; i < e->sdfDims.w; ++i)
            {
                float3 q = float3(e->points[i * 3], e->points[i * 3 + 1], e->points[i * 3 + 2]);
                float dd = length(pos - q);
                if (dd < best)
                {
                    best = dd;
                    from = q;
                }
            }
        }
        float3 dir = pos - from;
        float len = length(dir);
        if (len > 1e-6)
            t += dir / len * e->velocity.w;
    }
    int3 hi = pc.lo.xyz + pc.n.xyz - 1;
    s->u[uIndex(d, c.x, c.y, c.z)] = lerp(s->u[uIndex(d, c.x, c.y, c.z)], t.x, wgt);
    s->v[vIndex(d, c.x, c.y, c.z)] = lerp(s->v[vIndex(d, c.x, c.y, c.z)], t.y, wgt);
    s->w[wIndex(d, c.x, c.y, c.z)] = lerp(s->w[wIndex(d, c.x, c.y, c.z)], t.z, wgt);
    if (c.x == hi.x)
        s->u[uIndex(d, c.x + 1, c.y, c.z)] = lerp(s->u[uIndex(d, c.x + 1, c.y, c.z)], t.x, wgt);
    if (c.y == hi.y)
        s->v[vIndex(d, c.x, c.y + 1, c.z)] = lerp(s->v[vIndex(d, c.x, c.y + 1, c.z)], t.y, wgt);
    if (c.z == hi.z)
        s->w[wIndex(d, c.x, c.y, c.z + 1)] = lerp(s->w[wIndex(d, c.x, c.y, c.z + 1)], t.z, wgt);
}

// Advection: a = source field, b = hat, c = low bound, d = high bound; n = field dims; f.xyz = offset; k.x zero outside,
// k.y scalar cells (solid cells stay 0), k.z MacCormack. -------------------------------------------------------------

[shader("compute")]
[numthreads(4, 4, 4)]
void advectHatCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 n = pc.n.xyz;
    if (any(int3(tid) >= n))
        return;
    uint idx = cellIndex(int3(tid), n);
    if (pc.k.y != 0 && s->solid[idx] != 0)
    {
        pc.b[idx] = 0.0;
        if (pc.k.z != 0)
        {
            pc.c[idx] = 0.0;
            pc.d[idx] = 0.0;
        }
        return;
    }
    float3 from = traceBack(s, float3(tid) + pc.f.xyz, s->up.w);
    float lo, hi;
    pc.b[idx] = sampleField(pc.a, n, pc.f.xyz, from, pc.k.x != 0, lo, hi);
    if (pc.k.z != 0)
    {
        pc.c[idx] = lo;
        pc.d[idx] = hi;
    }
}

/** a = original, b = hat, c = low, d = high; writes the corrected value back into c (k.w clamps at 0). */
[shader("compute")]
[numthreads(4, 4, 4)]
void advectCorrectCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 n = pc.n.xyz;
    if (any(int3(tid) >= n))
        return;
    uint idx = cellIndex(int3(tid), n);
    float3 ahead = traceBack(s, float3(tid) + pc.f.xyz, -s->up.w);
    float3 from = traceBack(s, float3(tid) + pc.f.xyz, s->up.w);
    float q = pc.b[idx];
    if (insideBy(from, s->dims.xyz, 1.0) && insideBy(ahead, s->dims.xyz, 1.0))
    {
        float back = sampleSimple(pc.b, n, pc.f.xyz, ahead, pc.k.x != 0);
        q = clamp(pc.b[idx] + 0.5 * (pc.a[idx] - back), pc.c[idx], pc.d[idx]);
    }
    pc.c[idx] = pc.k.w != 0 ? max(q, 0.0) : q;
}

/** b = max(a, 0) over n.x values. */
[shader("compute")]
[numthreads(64, 1, 1)]
void clampCopyCS(uint3 tid: SV_DispatchThreadID)
{
    uint i = tid.x + tid.y * 4194240u;
    if (i >= uint(pc.n.x))
        return;
    pc.b[i] = pc.k.x != 0 ? max(pc.a[i], 0.0) : pc.a[i];
}

/** b[y + n.y * z] = the sum of row x of a; run three times (rows, then rows of those, ...) it totals a grid. */
[shader("compute")]
[numthreads(8, 8, 1)]
void sumRowsCS(uint3 tid: SV_DispatchThreadID)
{
    int3 n = pc.n.xyz;
    if (int(tid.x) >= n.y || int(tid.y) >= n.z)
        return;
    float total = 0.0;
    for (int x = 0; x < n.x; ++x)
        total += pc.a[cellIndex(int3(x, int(tid.x), int(tid.y)), n)];
    pc.b[tid.x + uint(n.y) * tid.y] = total;
}

/** a scaled so its total c[0] doesn't exceed the one it had before, b[0]: moving gas never makes any. */
[shader("compute")]
[numthreads(4, 4, 4)]
void capTotalCS(uint3 tid: SV_DispatchThreadID)
{
    if (any(int3(tid) >= pc.n.xyz) || pc.c[0] <= pc.b[0] || pc.c[0] <= 0.0)
        return;
    pc.a[cellIndex(int3(tid), pc.n.xyz)] *= pc.b[0] / pc.c[0];
}

// Burning and forces -----------------------------------------------------------------------------------------------

[shader("compute")]
[numthreads(4, 4, 4)]
void burnCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 c = int3(tid);
    if (any(c >= s->dims.xyz))
        return;
    uint idx = cellIndex(c, s->dims.xyz);
    s->expansion[idx] = 0.0;
    if (s->fuel[idx] <= 0.0 || s->temperature[idx] < s->p1.w || s->solid[idx] != 0)
        return;
    float b = s->fuel[idx] * (1.0 - s->p2.x);
    s->fuel[idx] -= b;
    s->temperature[idx] += b * s->p2.y;
    s->density[idx] += b * s->p2.z;
    s->flame[idx] = min(1.0, s->flame[idx] + b * s->p3.x);
    s->expansion[idx] = b * s->p3.y * s->p2.w;
    float thin = exp(-b * s->p2.w);
    s->density[idx] *= thin;
    s->fuel[idx] *= thin;
}

float3 cellVelocity(Scene* s, int3 c)
{
    int3 d = s->dims.xyz;
    c = clamp(c, int3(0), d - 1);
    return 0.5 * float3(s->u[uIndex(d, c.x, c.y, c.z)] + s->u[uIndex(d, c.x + 1, c.y, c.z)],
                        s->v[vIndex(d, c.x, c.y, c.z)] + s->v[vIndex(d, c.x, c.y + 1, c.z)],
                        s->w[wIndex(d, c.x, c.y, c.z)] + s->w[wIndex(d, c.x, c.y, c.z + 1)]);
}

[shader("compute")]
[numthreads(4, 4, 4)]
void cellVelocityCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 c = int3(tid);
    if (any(c >= s->dims.xyz))
        return;
    uint idx = cellIndex(c, s->dims.xyz);
    float3 v = cellVelocity(s, c);
    s->cellVel[idx * 3] = v.x;
    s->cellVel[idx * 3 + 1] = v.y;
    s->cellVel[idx * 3 + 2] = v.z;
}

[shader("compute")]
[numthreads(4, 4, 4)]
void curlCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 c = int3(tid);
    if (any(c >= s->dims.xyz))
        return;
    float inv2h = 0.5 / s->origin.w;
    float3 dx = (cellVelocity(s, c + int3(1, 0, 0)) - cellVelocity(s, c - int3(1, 0, 0))) * inv2h;
    float3 dy = (cellVelocity(s, c + int3(0, 1, 0)) - cellVelocity(s, c - int3(0, 1, 0))) * inv2h;
    float3 dz = (cellVelocity(s, c + int3(0, 0, 1)) - cellVelocity(s, c - int3(0, 0, 1))) * inv2h;
    float3 w = float3(dy.z - dz.y, dz.x - dx.z, dx.y - dy.x);
    uint idx = cellIndex(c, s->dims.xyz);
    s->curl[idx * 3] = w.x;
    s->curl[idx * 3 + 1] = w.y;
    s->curl[idx * 3 + 2] = w.z;
    s->curlLen[idx] = length(w);
}

float forceWeight(ForceG* f, float3 pos)
{
    float radius = f->params.x;
    if (radius <= 0.0)
        return 1.0;
    float d = length(pos - f->centre.xyz);
    if (d >= radius)
        return 0.0;
    float inner = (1.0 - clamp(f->params.y, 0.0, 1.0)) * radius;
    if (d <= inner)
        return 1.0;
    float t = (d - inner) / max(radius - inner, 1e-9);
    return 1.0 - t * t * (3.0 - 2.0 * t);
}

/** k.x: 1 when curl was computed (vorticity on). */
[shader("compute")]
[numthreads(4, 4, 4)]
void accelCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 c = int3(tid);
    int3 d = s->dims.xyz;
    if (any(c >= d))
        return;
    uint idx = cellIndex(c, d);
    float3 a = float3(0.0);
    if (s->solid[idx] == 0)
    {
        float presence = min(1.0, s->density[idx] + s->temperature[idx] + s->fuel[idx]);
        a = s->up.xyz * (s->p0.x * s->temperature[idx] - s->p0.y * s->density[idx]);
        if (pc.k.x != 0)
        {
            int3 xp = clamp(c + int3(1, 0, 0), int3(0), d - 1), xm = clamp(c - int3(1, 0, 0), int3(0), d - 1);
            int3 yp = clamp(c + int3(0, 1, 0), int3(0), d - 1), ym = clamp(c - int3(0, 1, 0), int3(0), d - 1);
            int3 zp = clamp(c + int3(0, 0, 1), int3(0), d - 1), zm = clamp(c - int3(0, 0, 1), int3(0), d - 1);
            float3 grad = float3(s->curlLen[cellIndex(xp, d)] - s->curlLen[cellIndex(xm, d)], s->curlLen[cellIndex(yp, d)] - s->curlLen[cellIndex(ym, d)],
                                 s->curlLen[cellIndex(zp, d)] - s->curlLen[cellIndex(zm, d)]);
            float gl = length(grad);
            if (gl > 1e-6)
            {
                float3 w = float3(s->curl[idx * 3], s->curl[idx * 3 + 1], s->curl[idx * 3 + 2]);
                int3 far = d - 1 - c;
                int edge = min(min(min(c.x, c.y), c.z), min(min(far.x, far.y), far.z));
                a += clamp(float(edge - 1) / 4.0, 0.0, 1.0) * presence * s->p0.z * cross(grad / gl, w);
            }
        }
        float3 pos = cellCentre(s, c);
        if (s->p0.w > 0.0 && presence > 0.0)
            a += s->p0.w * presence * curlNoise(seed64(s->seed), pos, s->p1.x, s->p1.y);
        for (uint i = 0; i < s->counts.z; ++i)
        {
            ForceG* f = s->forces + i;
            float wgt = forceWeight(f, pos) * f->axis.w;
            if (wgt == 0.0)
                continue;
            uint kind = uint(f->centre.w + 0.5);
            if (kind == 0)
                a += f->axis.xyz * wgt;
            else if (kind == 1)
            {
                float3 r = pos - f->centre.xyz;
                float len = length(r);
                if (len > 1e-6)
                    a += r / len * wgt;
            }
            else if (kind == 2)
            {
                float3 r = pos - f->centre.xyz;
                float3 perp = r - f->axis.xyz * dot(r, f->axis.xyz);
                float len = length(perp);
                if (len > 1e-6)
                    a += cross(f->axis.xyz, perp / len) * wgt;
            }
            else
                a += wgt * presence * curlNoise(seed64(f->seed), pos, f->params.z, s->p1.z);
        }
    }
    s->accel[idx * 3] = a.x;
    s->accel[idx * 3 + 1] = a.y;
    s->accel[idx * 3 + 2] = a.z;
}

float accelAt(Scene* s, int3 c, int axis)
{
    c = clamp(c, int3(0), s->dims.xyz - 1);
    return s->accel[cellIndex(c, s->dims.xyz) * 3 + uint(axis)];
}

/** Faces normal to axis k.x take the acceleration of the cells either side, then drift toward the wind. */
[shader("compute")]
[numthreads(4, 4, 4)]
void faceAccelCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int axis = int(pc.k.x);
    int3 d = s->dims.xyz;
    int3 n = d;
    n[axis] += 1;
    int3 c = int3(tid);
    if (any(c >= n))
        return;
    int3 below = c;
    below[axis] -= 1;
    float a = 0.5 * (accelAt(s, below, axis) + accelAt(s, c, axis));
    float* field = axis == 0 ? s->u : (axis == 1 ? s->v : s->w);
    uint idx = cellIndex(c, n);
    float f = field[idx] + s->up.w * a;
    // k.y: a graph's acceleration alone; the wind has had its turn.
    field[idx] = pc.k.y != 0 ? f : f + (s->wind[axis] - f) * s->wind.w;
}

// Projection -------------------------------------------------------------------------------------------------------

/** Faces against walls and solids take the wall's velocity (k.x the axis). */
[shader("compute")]
[numthreads(4, 4, 4)]
void wallFacesCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int axis = int(pc.k.x);
    int3 d = s->dims.xyz;
    int3 n = d;
    n[axis] += 1;
    int3 c = int3(tid);
    if (any(c >= n))
        return;
    bool edge = c[axis] == 0 || c[axis] == d[axis];
    bool wall;
    if (edge)
        wall = axis == 1 ? (c[axis] == 0 && s->decay2.y > 0.5) : s->decay2.z > 0.5;
    else
    {
        int3 below = c;
        below[axis] -= 1;
        wall = isSolid(s, below) || isSolid(s, c);
    }
    if (!wall)
        return;
    float* field = axis == 0 ? s->u : (axis == 1 ? s->v : s->w);
    field[cellIndex(c, n)] = edge ? 0.0 : s->colliderVel[axis];
}

/** a = level 0 right-hand side: divergence less expansion. */
[shader("compute")]
[numthreads(4, 4, 4)]
void divergenceCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 d = s->dims.xyz;
    int3 c = int3(tid);
    if (any(c >= d))
        return;
    uint idx = cellIndex(c, d);
    if (s->solid[idx] != 0)
    {
        pc.a[idx] = 0.0;
        return;
    }
    float div = (s->u[uIndex(d, c.x + 1, c.y, c.z)] - s->u[uIndex(d, c.x, c.y, c.z)] + s->v[vIndex(d, c.x, c.y + 1, c.z)] - s->v[vIndex(d, c.x, c.y, c.z)] +
                 s->w[wIndex(d, c.x, c.y, c.z + 1)] - s->w[wIndex(d, c.x, c.y, c.z)]) / s->origin.w;
    pc.a[idx] = div - s->expansion[idx];
}

// Level buffers in the push: a = phi, b = f, c = r, d = solid (as uint); n = dims; f.x = spacing; k.x = colour.

bool neighbourPhi(int3 c, int axis, int dir, int3 n, uint* solid, float* phi, out float value)
{
    Scene* s = pc.scene;
    c[axis] += dir;
    value = 0.0;
    if (c[axis] < 0 || c[axis] >= n[axis])
    {
        bool wall = axis == 1 ? (dir < 0 && s->decay2.y > 0.5) : s->decay2.z > 0.5;
        return !wall;
    }
    uint idx = cellIndex(c, n);
    if (solid[idx] != 0)
        return false;
    value = phi[idx];
    return true;
}

[shader("compute")]
[numthreads(4, 4, 4)]
void smoothCS(uint3 tid: SV_DispatchThreadID)
{
    int3 n = pc.n.xyz;
    int3 c = int3(tid);
    if (any(c >= n) || ((c.x + c.y + c.z) & 1) != int(pc.k.x))
        return;
    uint* solid = (uint*)uint64_t(pc.d);
    uint idx = cellIndex(c, n);
    if (solid[idx] != 0)
        return;
    float sum = 0.0, val;
    int diag = 0;
    for (int axis = 0; axis < 3; ++axis)
        for (int dir = -1; dir <= 1; dir += 2)
            if (neighbourPhi(c, axis, dir, n, solid, pc.a, val))
            {
                sum += val;
                ++diag;
            }
    float h2 = pc.f.x * pc.f.x;
    pc.a[idx] = diag > 0 ? (sum - h2 * pc.b[idx]) / float(diag) : 0.0;
}

[shader("compute")]
[numthreads(4, 4, 4)]
void residualCS(uint3 tid: SV_DispatchThreadID)
{
    int3 n = pc.n.xyz;
    int3 c = int3(tid);
    if (any(c >= n))
        return;
    uint* solid = (uint*)uint64_t(pc.d);
    uint idx = cellIndex(c, n);
    if (solid[idx] != 0)
    {
        pc.c[idx] = 0.0;
        return;
    }
    float sum = 0.0, val;
    int diag = 0;
    for (int axis = 0; axis < 3; ++axis)
        for (int dir = -1; dir <= 1; dir += 2)
            if (neighbourPhi(c, axis, dir, n, solid, pc.a, val))
            {
                sum += val;
                ++diag;
            }
    pc.c[idx] = pc.b[idx] - (sum - float(diag) * pc.a[idx]) / (pc.f.x * pc.f.x);
}

/** Coarse cell (n = coarse dims, lo.xyz = fine dims): a = fine residual, b = fine solid, c = coarse f, d = coarse phi (zeroed). */
[shader("compute")]
[numthreads(4, 4, 4)]
void restrictCS(uint3 tid: SV_DispatchThreadID)
{
    int3 n = pc.n.xyz, fn = pc.lo.xyz;
    int3 c = int3(tid);
    if (any(c >= n))
        return;
    uint* fineSolid = (uint*)uint64_t(pc.b);
    float sum = 0.0;
    int count = 0;
    for (int k = 0; k < 8; ++k)
    {
        int3 f = c * 2 + int3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
        if (any(f >= fn))
            continue;
        uint fi = cellIndex(f, fn);
        if (fineSolid[fi] != 0)
            continue;
        sum += pc.a[fi];
        ++count;
    }
    uint idx = cellIndex(c, n);
    pc.c[idx] = count > 0 ? sum / float(count) : 0.0;
    pc.d[idx] = 0.0;
}

/** Coarse solid: every fine child solid. a = fine solid, b = coarse solid; n coarse dims, lo fine dims. */
[shader("compute")]
[numthreads(4, 4, 4)]
void restrictSolidCS(uint3 tid: SV_DispatchThreadID)
{
    int3 n = pc.n.xyz, fn = pc.lo.xyz;
    int3 c = int3(tid);
    if (any(c >= n))
        return;
    uint* fine = (uint*)uint64_t(pc.a);
    uint* coarse = (uint*)uint64_t(pc.b);
    uint all = 1;
    for (int k = 0; k < 8; ++k)
    {
        int3 f = c * 2 + int3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
        if (any(f >= fn))
            continue;
        if (fine[cellIndex(f, fn)] == 0)
            all = 0;
    }
    coarse[cellIndex(c, n)] = all;
}

/** Fine phi gains the coarse correction: a = fine phi, b = fine solid, c = coarse phi, d = coarse solid; n fine dims, lo coarse dims. */
[shader("compute")]
[numthreads(4, 4, 4)]
void prolongCS(uint3 tid: SV_DispatchThreadID)
{
    int3 n = pc.n.xyz;
    int3 c = int3(tid);
    if (any(c >= n))
        return;
    uint* solid = (uint*)uint64_t(pc.b);
    uint idx = cellIndex(c, n);
    if (solid[idx] != 0)
        return;
    uint* coarseSolid = (uint*)uint64_t(pc.d);
    int3 cn = pc.lo.xyz, base = c / 2;
    float sum = 0.0, weight = 0.0;
    for (int corner = 0; corner < 8; ++corner)
    {
        int3 q = base;
        float w = 1.0;
        bool wall = false, open = false;
        for (int a = 0; a < 3; ++a)
        {
            if (((corner >> a) & 1) == 0)
            {
                w *= 0.75;
                continue;
            }
            w *= 0.25;
            q[a] += (c[a] & 1) != 0 ? 1 : -1;
            if (q[a] < 0 || q[a] >= cn[a])
            {
                if (a == 1 ? (q[a] < 0 && pc.scene->decay2.y > 0.5) : pc.scene->decay2.z > 0.5)
                    wall = true;
                else
                    open = true;
            }
        }
        if (wall)
            continue;
        if (!open)
        {
            uint qi = cellIndex(q, cn);
            if (coarseSolid[qi] != 0)
                continue;
            sum += w * pc.c[qi];
        }
        weight += w;
    }
    if (weight > 0.0)
        pc.a[idx] += sum / weight;
}

/** u -= grad phi across faces normal to axis k.x between fluid cells or open boundaries. a = phi. */
[shader("compute")]
[numthreads(4, 4, 4)]
void gradientCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int axis = int(pc.k.x);
    int3 d = s->dims.xyz;
    int3 n = d;
    n[axis] += 1;
    int3 c = int3(tid);
    if (any(c >= n))
        return;
    int3 below = c;
    below[axis] -= 1;
    float pa = 0.0, pb = 0.0;
    bool wa = false, wb = false;
    for (int side = 0; side < 2; ++side)
    {
        int3 q = side == 0 ? below : c;
        bool wall;
        float phi = 0.0;
        if (any(q < 0) || any(q >= d))
            wall = (q.y < 0 && s->decay2.y > 0.5) || ((q.x < 0 || q.x >= d.x || q.z < 0 || q.z >= d.z) && s->decay2.z > 0.5);
        else
        {
            uint qi = cellIndex(q, d);
            wall = s->solid[qi] != 0;
            phi = pc.a[qi];
        }
        if (side == 0)
        {
            pa = phi;
            wa = wall;
        }
        else
        {
            pb = phi;
            wb = wall;
        }
    }
    if (wa || wb)
        return;
    float* field = axis == 0 ? s->u : (axis == 1 ? s->v : s->w);
    field[cellIndex(c, n)] -= (pb - pa) / s->origin.w;
}

// A graph's stage reads and writes float4s: scalars, then velocity and solid, then custom grids. a = that buffer.

[shader("compute")]
[numthreads(4, 4, 4)]
void packGraphCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 c = int3(tid);
    int3 d = s->dims.xyz;
    if (any(c >= d))
        return;
    uint i = cellIndex(c, d), n = uint(d.x * d.y * d.z);
    float4* out = (float4*)uint64_t(pc.a);
    out[i] = float4(s->density[i], s->temperature[i], s->fuel[i], s->flame[i]);
    out[n + i] = float4(cellVelocity(s, c), s->solid[i] != 0 ? 1.0 : 0.0);
    out[2 * n + i] = float4(s->custom[0][i], s->custom[1][i], s->custom[2][i], s->custom[3][i]);
}

[shader("compute")]
[numthreads(4, 4, 4)]
void unpackGraphCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 c = int3(tid);
    int3 d = s->dims.xyz;
    if (any(c >= d))
        return;
    uint i = cellIndex(c, d), n = uint(d.x * d.y * d.z);
    float4* got = (float4*)uint64_t(pc.a);
    float4 v = got[n + i];
    uint solid = v.w >= 0.5 ? 1 : 0;
    float4 sc = solid != 0 ? float4(0.0) : got[i];
    s->solid[i] = solid;
    s->density[i] = sc.x;
    s->temperature[i] = sc.y;
    s->fuel[i] = sc.z;
    s->flame[i] = sc.w;
    s->accel[i * 3] = v.x;
    s->accel[i * 3 + 1] = v.y;
    s->accel[i * 3 + 2] = v.z;
    float4 cu = got[2 * n + i];
    for (int k = 0; k < 4; ++k)
        s->custom[k][i] = cu[k];
}

// Dissipation ------------------------------------------------------------------------------------------------------

[shader("compute")]
[numthreads(4, 4, 4)]
void dissipateCS(uint3 tid: SV_DispatchThreadID)
{
    Scene* s = pc.scene;
    int3 c = int3(tid);
    int3 d = s->dims.xyz;
    if (any(c > d))
        return;
    if (all(c < d))
    {
        uint idx = cellIndex(c, d);
        s->density[idx] *= s->decay.x;
        s->temperature[idx] *= s->decay.y;
        s->flame[idx] *= s->decay.z;
        s->fuel[idx] *= s->decay.w;
    }
    float kv = s->decay2.x * sponge(s, c);
    if (c.x <= d.x && c.y < d.y && c.z < d.z)
        s->u[uIndex(d, c.x, c.y, c.z)] *= kv;
    if (c.x < d.x && c.y <= d.y && c.z < d.z)
        s->v[vIndex(d, c.x, c.y, c.z)] *= kv;
    if (c.x < d.x && c.y < d.y && c.z <= d.z)
        s->w[wIndex(d, c.x, c.y, c.z)] *= kv;
}
