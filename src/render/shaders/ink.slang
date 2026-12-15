// Ink: lines from the prepass, drawn into the jittered scene so the temporal history anti-aliases them like geometry.
// inkEdgePS finds, between each pixel and its right and lower neighbours, whether a Line Set draws a line there;
// inkDrawPS turns the edges within reach of a pixel into lines of the set's width with analytic coverage.

#include "scene_color.slang"

static const uint kOutline = 1u;      // against the background
static const uint kContour = 2u;      // a depth jump to a surface behind
static const uint kCrease = 4u;       // normals turning sharply on one object
static const uint kMaterial = 8u;     // material change on one object
static const uint kIntersection = 16u; // two objects meeting with no depth jump
static const uint kObject = 32u;      // any edge between two objects

static const uint kWorldWidth = 1u; // InkSet::flags: width in cm instead of pixels

static const uint kInstanceBits = 0x1FFFFFu; // the id's low 21 bits: instance + 1; the high 11: material slot
static const uint kNoInstance = 0x1FFFFFu;   // depth but no id: a heightfield, which takes the terrain entry

struct InkSet
{
    uint types;
    float creaseCos;   // a crease where neighbouring normals turn past this
    float depthStep;   // contour: depth jump past the predicted surface, relative to distance
    float width;       // pixels, or cm with kWorldWidth
    float innerWidth;  // width scale of crease, material and intersection lines
    float lightWidth;  // 0 to 1: how much thinner lines get where the light faces the surface
    float taperDistance; // cm from the camera where the width has fallen to taperMin; 0 off
    float taperMin;
    float4 color;      // linear rgb, opacity
    float surface;     // 0 paints the colour, 1 darkens what is under the line instead
    float darken;      // what the surface is multiplied by at surface 1
    float wobble;      // pixels the line wanders
    float wobbleScale; // pixels per wave
    uint flags;
    float maxWidth;    // pixels: kWorldWidth lines never draw wider
    uint pad0, pad1;
};

/** Per instance and per material slot: the sets it is in, a width scale and a colour override (rgba8, a its mix). */
struct InkEntry
{
    uint sets;
    uint color;
    float width;
    uint pad;
};

struct InkPush
{
    float4x4 invProj; // clip to camera-relative view space, jittered like the prepass
    float4 size;      // xy extent, zw its inverse
    InkSet* sets;
    InkEntry* instances;
    InkEntry* materials; // 2048 slots; 0 is no material
    uint instanceCount;
    uint setCount;
    float4 light;  // xyz world direction toward the light, w: pixels per cm at 1 cm (perspective) or anywhere (ortho)
    float4 params; // x: search radius in pixels, y: 1 for an orthographic camera, z: sets heightfields are in, w: display gamma
};

[[vk::push_constant]] InkPush pc;

[[vk::binding(0, 0)]] Sampler2D depthTex;   // prepass depth, reversed-Z
[[vk::binding(1, 0)]] Sampler2D normalTex;  // prepass world normal scaled by 2 - roughness, zero where nothing was drawn
[[vk::binding(2, 0)]] Sampler2D<uint> idTex;   // inkIdPS
[[vk::binding(3, 0)]] Sampler2D<uint> edgeTex; // inkEdgePS

struct InkOut
{
    float4 pos : SV_Position;
};

[shader("vertex")]
InkOut inkVS(uint vid: SV_VertexID)
{
    float2 uv = float2((vid << 1) & 2, vid & 2);
    InkOut o;
    o.pos = float4(uv * 2.0 - 1.0, 0.0, 1.0);
    return o;
}

int2 clampPixel(int2 p)
{
    return clamp(p, int2(0), int2(pc.size.xy) - 1);
}

float depthAt(int2 p)
{
    return depthTex.Load(int3(clampPixel(p), 0)).r;
}

/** Distance from the eye in cm at a pixel of the given depth: what the width tapers and scales by. */
float viewDistance(int2 p, float depth)
{
    float2 ndc = (float2(p) + 0.5) * pc.size.zw * 2.0 - 1.0;
    float4 v = mul(pc.invProj, float4(ndc, depth, 1.0));
    v.xyz /= v.w;
    return pc.params.y > 0.5 ? abs(v.z) : length(v.xyz);
}

float3 normalAt(int2 p)
{
    float3 n = normalTex.Load(int3(clampPixel(p), 0)).xyz;
    return dot(n, n) > 0.01 ? normalize(n) : float3(0.0);
}

uint idAt(int2 p)
{
    return idTex.Load(int3(clampPixel(p), 0));
}

/** The instance key of a drawn pixel: kNoInstance for heightfields. */
uint instanceOf(uint id)
{
    uint i = id & kInstanceBits;
    return i == 0u ? kNoInstance : i - 1u;
}

uint materialOf(uint id)
{
    return id >> 21;
}

InkEntry instanceEntry(uint instance)
{
    if (instance == kNoInstance || instance >= pc.instanceCount)
    {
        InkEntry e;
        e.sets = asuint(pc.params.z);
        e.color = 0u;
        e.width = 1.0;
        e.pad = 0u;
        return e;
    }
    return pc.instances[instance];
}

/** The sets a pixel's surface draws lines in: its object's, less any its material turns off. */
uint setsOf(uint id)
{
    uint sets = instanceEntry(instanceOf(id)).sets;
    uint m = materialOf(id);
    if (m != 0u)
        sets &= pc.materials[m].sets;
    return sets;
}

/** Depth relative to the eye at p, extrapolated from the pixel before it along dir; false where there is none. */
bool predicted(int2 p, int2 dir, float lp, out float prediction)
{
    float d = depthAt(p - dir);
    prediction = 0.0;
    if (d <= 0.0)
        return false;
    prediction = 2.0 * lp - viewDistance(p - dir, d);
    return true;
}

/**
 * The line on the edge between p and q = p + dir, packed in 9 bits: strength (4), the Line Set (3), whether q owns it
 * (the nearer surface, whose set and style it takes) and whether it is an inner line. 0 for none.
 */
uint edgeBetween(int2 p, int2 dir)
{
    int2 q = p + dir;
    if (any(q >= int2(pc.size.xy)))
        return 0u;
    float dp = depthAt(p), dq = depthAt(q);
    bool hitP = dp > 0.0, hitQ = dq > 0.0;
    if (!hitP && !hitQ)
        return 0u;
    bool ownerQ = !hitP || (hitQ && dq > dp);
    uint idP = hitP ? idAt(p) : 0u, idQ = hitQ ? idAt(q) : 0u;
    uint ownerId = ownerQ ? idQ : idP;
    uint sets = setsOf(ownerId) & ((1u << pc.setCount) - 1u);
    if (sets == 0u)
        return 0u;

    if (hitP && hitQ)
    {
        float lp = viewDistance(p, dp), lq = viewDistance(q, dq);
        // A depth jump is what the surface's own slope does not explain: extrapolate each side across the edge.
        float fromP, fromQ;
        float jumpP = predicted(p, dir, lp, fromP) ? abs(lq - fromP) : abs(lq - lp);
        float jumpQ = predicted(q, -dir, lq, fromQ) ? abs(lp - fromQ) : abs(lq - lp);
        float jump = min(jumpP, jumpQ) / max(min(lp, lq), 1e-3);
        bool sameObject = instanceOf(idP) == instanceOf(idQ);
        float creaseDot = dot(normalAt(p), normalAt(q));
        bool material = sameObject && materialOf(idP) != materialOf(idQ);
        for (uint s = 0u; s < pc.setCount; ++s)
        {
            if ((sets & (1u << s)) == 0u)
                continue;
            InkSet set = pc.sets[s];
            bool isContour = jump > set.depthStep;
            uint hit = 0u;
            bool inner = false;
            if (isContour && (set.types & kContour) != 0u)
                hit = 15u;
            else if (!sameObject && (set.types & kObject) != 0u)
                hit = 15u;
            else if (!sameObject && !isContour && (set.types & kIntersection) != 0u)
            {
                hit = 15u;
                inner = true;
            }
            else if (sameObject && !isContour && (set.types & kCrease) != 0u && creaseDot < set.creaseCos)
            {
                // Strength eases in over a few degrees past the threshold, so a crease near it does not flicker.
                hit = uint(saturate((set.creaseCos - creaseDot) * 20.0 + 0.25) * 15.0);
                inner = true;
            }
            else if (material && !isContour && (set.types & kMaterial) != 0u)
            {
                hit = 15u;
                inner = true;
            }
            if (hit != 0u)
                return hit | (s << 4) | (ownerQ ? 0x80u : 0u) | (inner ? 0x100u : 0u);
        }
        return 0u;
    }
    for (uint s = 0u; s < pc.setCount; ++s)
        if ((sets & (1u << s)) != 0u && (pc.sets[s].types & kOutline) != 0u)
            return 15u | (s << 4) | (ownerQ ? 0x80u : 0u);
    return 0u;
}

[shader("fragment")]
uint inkEdgePS(InkOut i) : SV_Target
{
    int2 p = int2(i.pos.xy);
    return edgeBetween(p, int2(1, 0)) | (edgeBetween(p, int2(0, 1)) << 16);
}

float hash12(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float valueNoise(float2 x)
{
    float2 i = floor(x), f = frac(x);
    float2 u = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(hash12(i), hash12(i + float2(1, 0)), u.x), lerp(hash12(i + float2(0, 1)), hash12(i + float2(1, 1)), u.x), u.y);
}

float4 unpackColor(uint c)
{
    return float4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24) / 255.0;
}

/** Width in pixels of a line its owner pixel o draws for set s. */
float lineWidth(int2 o, InkSet set, bool inner, InkEntry object, InkEntry material)
{
    float depth = depthAt(o);
    float dist = viewDistance(o, depth);
    float w = set.width;
    if ((set.flags & kWorldWidth) != 0u)
        w = min(w * (pc.params.y > 0.5 ? pc.light.w : pc.light.w / max(dist, 1e-3)), set.maxWidth);
    if (inner)
        w *= set.innerWidth;
    w *= object.width * material.width;
    if (set.taperDistance > 0.0)
        w *= lerp(1.0, set.taperMin, saturate(dist / set.taperDistance));
    if (set.lightWidth > 0.0)
    {
        float lit = saturate(dot(normalAt(o), pc.light.xyz));
        w *= 1.0 - set.lightWidth * lit;
    }
    return w;
}

/** Distance from c to the unit segment from a to a + along. */
float segmentDistance(float2 c, float2 a, float2 along)
{
    float t = saturate(dot(c - a, along));
    return length(c - (a + along * t));
}

struct InkBlend
{
    float4 color : SV_Target; // rgb added; a multiplies what is under it
    float depth : SV_Depth;   // the owner's, so what draws after the scene (the grid) stays under the line
};

[shader("fragment")]
InkBlend inkDrawPS(InkOut i)
{
    int2 p = int2(i.pos.xy);
    int r = int(pc.params.x);
    float best = 0.0;
    float3 color = float3(0.0);
    float surface = 0.0, darken = 1.0, depth = 0.0;
    for (int y = -r; y <= r; ++y)
        for (int x = -r; x <= r; ++x)
        {
            int2 a = p + int2(x, y);
            if (any(a < int2(0)) || any(a >= int2(pc.size.xy)))
                continue;
            uint both = edgeTex.Load(int3(a, 0));
            if (both == 0u)
                continue;
            for (uint k = 0u; k < 2u; ++k)
            {
                uint e = k == 0u ? both & 0xFFFFu : both >> 16;
                uint strength = e & 15u;
                if (strength == 0u)
                    continue;
                int2 dir = k == 0u ? int2(1, 0) : int2(0, 1);
                int2 o = (e & 0x80u) != 0u ? a + dir : a;
                InkSet set = pc.sets[(e >> 4) & 7u];
                uint id = idAt(o);
                InkEntry object = instanceEntry(instanceOf(id));
                uint slot = materialOf(id);
                InkEntry material;
                material.sets = ~0u;
                material.color = 0u;
                material.width = 1.0;
                material.pad = 0u;
                if (slot != 0u)
                    material = pc.materials[slot];
                float w = lineWidth(o, set, (e & 0x100u) != 0u, object, material);
                float2 c = float2(p) + 0.5;
                if (set.wobble > 0.0)
                {
                    float2 n = float2(valueNoise(c / max(set.wobbleScale, 1.0)), valueNoise(c / max(set.wobbleScale, 1.0) + 17.3));
                    c += (n - 0.5) * 2.0 * set.wobble;
                }
                // The edge is the side the two pixels share: the right side of a, or its bottom.
                float2 start = k == 0u ? float2(a) + float2(1.0, 0.0) : float2(a) + float2(0.0, 1.0);
                float2 along = k == 0u ? float2(0.0, 1.0) : float2(1.0, 0.0);
                float d = segmentDistance(c, start, along);
                float cover = saturate(w * 0.5 - d + 0.5) * float(strength) / 15.0 * set.color.a;
                if (cover <= best)
                    continue;
                best = cover;
                float3 lineColor = set.color.rgb;
                float4 objectColor = unpackColor(object.color), materialColor = unpackColor(material.color);
                lineColor = lerp(lineColor, objectColor.rgb, objectColor.a);
                lineColor = lerp(lineColor, materialColor.rgb, materialColor.a);
                color = lineColor;
                surface = set.surface;
                darken = set.darken;
                depth = depthAt(o);
            }
        }
    if (best <= 0.0)
        discard;
    InkBlend o;
    // The scene target holds colours compressed and before the tonemap, so the line colour goes in as display colours do.
    o.color = float4(best * fromDisplay(color, pc.params.w) * (1.0 - surface), 1.0 - best + best * surface * darken);
    o.depth = depth;
    return o;
}
