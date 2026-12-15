// Gaussian splats: one screen-aligned quad per splat, drawn in a back-to-front order the CPU sorts, blended over the scene
// with no depth write. Each splat's 3D covariance projects to a 2D ellipse through the view's Jacobian at its centre (EWA);
// the quad spans three standard deviations along the ellipse's axes and the fragment shader fades it as a Gaussian.

#include "scene_color.slang"

struct SplatPush
{
    float4x4 mvp;      // node space to clip, relative to the eye
    float4x4 toView;   // node space to view space
    float4 focal;      // x, y focal length in pixels, z, w viewport size in pixels
    float4 eyeLocal;   // xyz eye in node space (for SH), w splat scale
    float4 tint;       // rgb highlight (linear), w its mix
    uint* splats;      // stride words a splat
    uint* order;       // splat index per instance, back to front
    uint stride;
    uint shDegree;
    uint ortho;
    float gamma;
};

[[vk::push_constant]] SplatPush pc;

struct VSOut
{
    float4 pos : SV_Position;
    float2 offset : TEXCOORD0; // the quad corner in standard deviations along the ellipse's axes
    nointerpolation float4 color : COLOR;
};

float2 halves(uint w)
{
    return float2(f16tof32(w & 0xffffu), f16tof32(w >> 16));
}

static const float SH_C1 = 0.4886025119029199;
static const float SH_C2[5] = { 1.0925484305920792, -1.0925484305920792, 0.31539156525252005, -1.0925484305920792, 0.5462742152960396 };
static const float SH_C3[7] = { -0.5900435899266435, 2.890611442640554, -0.4570457994644658, 0.3731763325901154, -0.4570457994644658,
                                1.445305721320277, -0.5900435899266435 };

float3 shCoeff(uint base, uint k)
{
    // Coefficient k's RGB as three halves from word base on.
    const uint h = k * 3;
    const float a = f16tof32((pc.splats[base + (h >> 1)] >> ((h & 1) * 16)) & 0xffffu);
    const float b = f16tof32((pc.splats[base + ((h + 1) >> 1)] >> (((h + 1) & 1) * 16)) & 0xffffu);
    const float c = f16tof32((pc.splats[base + ((h + 2) >> 1)] >> (((h + 2) & 1) * 16)) & 0xffffu);
    return float3(a, b, c);
}

/** The view-dependent part of the colour past the base: the 3DGS SH basis up to degree 3. */
float3 shColor(uint base, float3 d)
{
    float3 c = float3(0.0);
    if (pc.shDegree == 0)
        return c;
    const float x = d.x, y = d.y, z = d.z;
    c += -SH_C1 * y * shCoeff(base, 0) + SH_C1 * z * shCoeff(base, 1) - SH_C1 * x * shCoeff(base, 2);
    if (pc.shDegree < 2)
        return c;
    const float xx = x * x, yy = y * y, zz = z * z, xy = x * y, yz = y * z, xz = x * z;
    c += SH_C2[0] * xy * shCoeff(base, 3) + SH_C2[1] * yz * shCoeff(base, 4) + SH_C2[2] * (2.0 * zz - xx - yy) * shCoeff(base, 5) +
         SH_C2[3] * xz * shCoeff(base, 6) + SH_C2[4] * (xx - yy) * shCoeff(base, 7);
    if (pc.shDegree < 3)
        return c;
    c += SH_C3[0] * y * (3.0 * xx - yy) * shCoeff(base, 8) + SH_C3[1] * xy * z * shCoeff(base, 9) +
         SH_C3[2] * y * (4.0 * zz - xx - yy) * shCoeff(base, 10) + SH_C3[3] * z * (2.0 * zz - 3.0 * xx - 3.0 * yy) * shCoeff(base, 11) +
         SH_C3[4] * x * (4.0 * zz - xx - yy) * shCoeff(base, 12) + SH_C3[5] * z * (xx - yy) * shCoeff(base, 13) +
         SH_C3[6] * x * (xx - 3.0 * yy) * shCoeff(base, 14);
    return c;
}

[shader("vertex")]
VSOut splatVS(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    VSOut o;
    o.pos = float4(2.0, 2.0, 2.0, 1.0);
    o.offset = float2(0.0);
    o.color = float4(0.0);
    const uint s = pc.order[iid];
    const uint base = s * pc.stride;
    const float3 centre = float3(asfloat(pc.splats[base]), asfloat(pc.splats[base + 1]), asfloat(pc.splats[base + 2]));
    const uint rgba = pc.splats[base + 3];
    const float2 c01 = halves(pc.splats[base + 4]), c23 = halves(pc.splats[base + 5]), c45 = halves(pc.splats[base + 6]);
    const float3x3 cov = float3x3(c01.x, c01.y, c23.x, c01.y, c23.y, c45.x, c23.x, c45.x, c45.y);

    const float4 clip = mul(pc.mvp, float4(centre, 1.0));
    const float3 v = mul(pc.toView, float4(centre, 1.0)).xyz;
    if (clip.w <= 1e-4 || any(abs(clip.xy) > 1.3 * clip.w))
        return o;
    // Covariance into view space, then onto the screen through the projection's Jacobian at the centre.
    const float3x3 w = float3x3(pc.toView[0].xyz, pc.toView[1].xyz, pc.toView[2].xyz);
    const float3x3 vc = mul(w, mul(cov, transpose(w)));
    float3x3 j;
    if (pc.ortho != 0)
        j = float3x3(pc.focal.x, 0.0, 0.0, 0.0, pc.focal.y, 0.0, 0.0, 0.0, 0.0);
    else
    {
        const float tz = max(-v.z, 1e-4);
        j = float3x3(pc.focal.x / tz, 0.0, pc.focal.x * v.x / (tz * tz), 0.0, pc.focal.y / tz, pc.focal.y * v.y / (tz * tz), 0.0, 0.0, 0.0);
    }
    const float3x3 sc = mul(j, mul(vc, transpose(j)));
    // A third of a pixel of blur keeps sub-pixel splats from aliasing.
    const float a = sc[0][0] + 0.3, b = sc[0][1], d = sc[1][1] + 0.3;
    const float mid = 0.5 * (a + d);
    const float root = sqrt(max(mid * mid - (a * d - b * b), 0.0));
    const float l1 = mid + root, l2 = max(mid - root, 0.0);
    float2 axis1 = abs(b) > 1e-6 ? normalize(float2(b, l1 - a)) : (a >= d ? float2(1.0, 0.0) : float2(0.0, 1.0));
    const float2 axis2 = float2(-axis1.y, axis1.x);
    const float r1 = 3.0 * sqrt(l1) * pc.eyeLocal.w, r2 = 3.0 * sqrt(l2) * pc.eyeLocal.w;
    if (r1 < 0.3)
        return o;
    // Corners of two triangles: (-1,-1) (1,-1) (1,1), (-1,-1) (1,1) (-1,1).
    const float2 corners[6] = { float2(-1, -1), float2(1, -1), float2(1, 1), float2(-1, -1), float2(1, 1), float2(-1, 1) };
    const float2 k = corners[vid % 6];
    const float2 px = k.x * axis1 * r1 + k.y * axis2 * r2;
    o.pos = clip;
    o.pos.xy += px * 2.0 / pc.focal.zw * clip.w;
    o.offset = k * 3.0;

    float3 col = float3(float(rgba & 0xffu), float((rgba >> 8) & 0xffu), float((rgba >> 16) & 0xffu)) / 255.0;
    if (pc.shDegree > 0)
        col += shColor(base + 8, normalize(centre - pc.eyeLocal.xyz));
    const float opacity = float(rgba >> 24) / 255.0;
    // Trainers fit colours to the photos' sRGB values: decode them to the display-linear values fromDisplay takes.
    col = saturate(col);
    col = select(col <= 0.04045, col / 12.92, pow((col + 0.055) / 1.055, 2.4));
    o.color = float4(lerp(col, pc.tint.rgb, pc.tint.w), opacity);
    return o;
}

[shader("fragment")]
float4 splatPS(VSOut i) : SV_Target
{
    const float alpha = i.color.a * exp(-0.5 * dot(i.offset, i.offset));
    if (alpha < 1.0 / 255.0)
        discard;
    return float4(fromDisplay(i.color.rgb, pc.gamma), min(alpha, 0.99));
}

struct DepthOut
{
    float4 color : SV_Target;
    float depth : SV_Depth;
};

/**
 * The depth pass after the blend: writes depth where a splat is a fifth opaque or more, so later passes see the capture's
 * surface. Pulled a hair toward the camera (reversed Z: larger is nearer), so a levelled floor at 0 hides the grid there.
 */
[shader("fragment")]
DepthOut splatDepthPS(VSOut i)
{
    if (i.color.a * exp(-0.5 * dot(i.offset, i.offset)) < 0.2)
        discard;
    DepthOut o;
    o.color = float4(0.0);
    o.depth = i.pos.z * 1.002;
    return o;
}
