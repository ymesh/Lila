#include "render/Renderer.h"

#include "render/LineBudget.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "core/Release.h"
#include "render/Atmosphere.h"
#include "render/Backdrop.h"
#include "render/CameraRelative.h"
#include "render/Compute.h"
#include "render/Displacement.h"
#include "render/DriverGuard.h"
#include "render/PaintGpu.h"
#include "render/PathTracer.h"
#include "render/DrawBatches.h"
#include "render/Environment.h"
#include "render/GpuImage.h"
#include "render/GpuProfile.h"
#include "render/HdrImage.h"
#include "render/HeightfieldRenderer.h"
#include "render/MeshPush.h"
#include "render/DisplayOptions.h"
#include "render/Surface.h"
#include "core/PrefStore.h"
#include "render/TextureStreaming.h"
#include "render/VirtualTexture.h"
#include "render/VulkanContext.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <tbb/parallel_for.h>
#include <tbb/task_group.h>

#include <algorithm>
#include <bit>
#include <set>
#include <span>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace lila::render
{
namespace
{
constexpr int kFramesInFlight = 2;
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
constexpr int kBrdfLutSize = 128;
constexpr float kXrayOpacity = 0.35f;

struct GridPush
{
    glm::mat4 invViewProj;
    glm::mat4 viewProj;
    glm::vec4 eye;
    glm::vec4 params;
    glm::vec4 color;
    glm::vec4 axisX;
    glm::vec4 axisZ;
    glm::vec4 origin; // xyz the grid origin, w how many pixels of depth slope to sink it by
    glm::vec4 offset; // the eye's ground coordinates from the grid origin: xy as they are (axes), zw wrapped by a major cell (lines)
    VkDeviceAddress volumes; // the volumes the grid fades behind, half resolution; 0 without
    uint32_t volumeWidth, volumeHeight;
};

/** GridPush::offset for a rebased frame, worked out in double so the lines stay exact far from the grid origin. */
glm::vec4 gridOffset(const FrameState& s)
{
    const glm::dvec3 d = s.eye - s.gridOrigin;
    const glm::dvec2 g = s.zUp ? glm::dvec2(d.x, d.y) : glm::dvec2(d.x, d.z);
    const double major = double(s.gridSpacing) * double(std::max(s.gridMajorEvery, 1));
    return glm::vec4(float(g.x), float(g.y), float(wrapped(g.x, major)), float(wrapped(g.y, major)));
}

struct GpuMesh;

/** One material section of a shaded batch, its push constants worked out once for as long as the frame draws the same list. */
struct SectionRecord
{
    uint32_t batch = 0; // in DrawBatches::shaded
    MeshSection section;
    GpuMesh* mesh = nullptr;
    MeshPush push;
    VkDescriptorSet set = VK_NULL_HANDLE;
    bool material = false;    // reads the frame's texture table
    bool translucent = false; // its material blends
    bool lean = false;        // draws with the lean pipelines (see leanPush)
    bool plain = false;       // draws with the plain ones in a plain frame (see plainPush)
};

/** What section records depend on besides the draws: frame settings, the texture table and the GPU mesh cache. */
struct RecordKey
{
    glm::vec4 params{0.0f}, env{0.0f}, backTint{0.0f};
    float gamma = 0.0f, saturation = 0.0f, keyTilt = 0.0f;
    uint32_t lightCount = 0;
    bool bevel = false, grey = false, twoSided = false, xray = false, table = false, instances = false, bindless = false, wire = false;
    uint64_t uploads = 0, evictions = 0;
    std::vector<uint32_t> textureTable;

    bool operator==(const RecordKey&) const = default;
};

// Draw-level bits above the material flags, matching mesh.slang.
constexpr uint32_t kVertexColorShaded = 1u << 11;
constexpr uint32_t kVertexColorUnlit = 1u << 12;
constexpr uint32_t kColorChannelShift = 13;
constexpr uint32_t kOneSidedLighting = 1u << 16;
constexpr uint32_t kNormalXY = 1u << 17; // two-channel normal map: Z rebuilt in the shader
constexpr uint32_t kGreyBase = 1u << 18;  // base colour map supplies opacity only
constexpr uint32_t kGrunge = 1u << 19;    // a grunge block follows the draw's style block
constexpr uint32_t kInstanceColor = 1u << 20; // the shader reads each placement's GpuInstance::tint

// Placeholder textures bound where a material has no map; never evicted.
constexpr uint64_t kWhiteSrgbKey = ~uint64_t(0);
constexpr uint64_t kWhiteLinearKey = ~uint64_t(0) - 1;
constexpr uint64_t kFlatNormalKey = ~uint64_t(0) - 2;
constexpr uint32_t kMaxMaterialSets = 1024;
/** Texture table entries: a bindless index, or a UDIM set's header (this bit, then its row count). */
constexpr uint32_t kUdimEntry = 0x80000000u;
constexpr uint32_t kNoSlot = 0xffffffffu;
constexpr uint32_t kNoHandle = 0xffffu;
constexpr uint32_t kMaxBindless = 16384;
constexpr uint32_t kNoStyle = 0xffffffffu;
constexpr uint32_t kMaterialBindings = 5; // base color, normal, ORM, emissive, stroke sheet

/**
 * A section whose shading reads no tangent, vertex colour or second uv: the lean pipelines specialise those reads away,
 * so the driver neither fetches them nor passes them on, which dense meshes are bound by.
 */
bool leanPush(uint32_t flags, uint32_t style)
{
    return style == kNoStyle && (flags & (MatNormalMap | MatUv1 | kVertexColorShaded | kVertexColorUnlit | kGrunge)) == 0;
}

/** A section of a default lit material: in a frame with nothing but environment or rig light (framePlain) it draws with the plain pipelines. */
bool plainPush(const MeshPush& p)
{
    return p.style == kNoStyle && (p.flags & (kGrunge | kVertexColorUnlit)) == 0 && p.extra.x <= 0.0f;
}

struct ContactPush
{
    glm::mat4 viewProj;
    glm::vec4 center;
    glm::vec4 axisA;
    glm::vec4 axisB;
};

struct AoPush
{
    glm::mat4 invProj;
    glm::mat4 view;
    glm::vec4 params; // radius, intensity, pixels per world unit at depth 1, orthographic
    glm::vec4 size;   // extent, 1 / extent
    glm::vec4 options{0.0f}; // x: 1 to take normals from the depth instead of the prepass
};

constexpr VkFormat kAoNormalFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat kAoFormat = VK_FORMAT_R32_SFLOAT;
constexpr uint32_t kMaxAoSets = 512;

/** The scene target's format: compressed linear radiance (see scene_color.slang), MSAA, blended and resolved. */
constexpr VkFormat kSceneFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat kSceneFallbackFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
/** Temporal antialiasing history, ping-ponged per viewport. */
constexpr VkFormat kHistoryFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

struct TaaPush
{
    glm::mat4 invViewProj;
    glm::mat4 prevViewProj;
    glm::vec4 size;
    glm::vec4 params; // weight of this frame, clip the history, ignore the history
};

/** The compose pass's settings, in a per-frame buffer its push constant points at. Matches compose.slang. */
struct ComposeParams
{
    glm::vec4 params; // display gamma, dither, exposure, tonemapper
    glm::vec4 grade;  // contrast, saturation, post stack on, AgX look
    glm::vec4 white;  // white balance, LUT intensity
    glm::vec4 lift;   // rgb, vignette
    glm::vec4 gamma;  // rgb, grain
    glm::vec4 gain;   // rgb, grain seed
    glm::vec4 lens;   // chromatic aberration, distortion, sharpen, bloom
    glm::vec4 size;
    glm::vec4 misc;   // auto exposure on, bloom scale, view LUT shaper range
    glm::vec4 offset;     // rgb, offset master
    glm::vec4 masters;    // lift, gamma, gain masters, curves on
    glm::vec4 shadows;    // rgb, shadows range
    glm::vec4 midtones;   // rgb
    glm::vec4 highlights; // rgb, highlights range
    glm::vec4 flare;      // x 1 to add the flare, y lens dirt intensity, z 1 when a dirt image is bound
    glm::vec4 halation;   // intensity, threshold, radius (bloom levels' share), 0
    glm::vec4 grain;      // size (pixels), colour amount, luminance response, 0
    glm::vec4 letterbox;  // aspect (0 none), opacity, 0, 0
    glm::vec4 halationTint; // rgb
};

struct ComposePush
{
    uint64_t params = 0;
    uint32_t pad[2]{};
};

/** One flaring light for flare.slang. */
struct FlareLight
{
    glm::vec4 screen{0.0f}; // uv, reversed-Z depth (0 for a direction), 1 when in front
    glm::vec4 color{0.0f};  // exposed radiance times flare intensity, scale
};

constexpr uint32_t kMaxFlareLights = 8;

/** Matches film.slang's FilmParams. */
struct FilmParams
{
    glm::mat4 invViewProj, prevViewProj;
    glm::vec4 size, dof, dof2, mb;
    glm::vec4 depthToView;
};

/** Matches flare.slang's FlareParams. */
struct FlareParams
{
    glm::vec4 size, a, b, c, tint, d;
    FlareLight lights[kMaxFlareLights];
};

struct BloomPush
{
    glm::vec4 size;   // destination extent, source texel size
    glm::vec4 params; // first level, tent radius
};

struct ExposurePush
{
    glm::vec4 size;
    glm::vec4 range; // first and last bin's log2 luminance, lowest and highest exposure (stops)
    glm::vec4 adapt; // blend this frame, compensation, low and high percentile
};

/** One light as mesh.slang reads it. */
struct GpuLight
{
    glm::vec4 position;  // xyz, w kind
    glm::vec4 direction; // xyz where the light travels, w range (cm, 0 none)
    glm::vec4 radiance;  // rgb, w radius (cm)
    glm::vec4 cone;      // cos outer, 1 / (cos inner - cos outer), width, height
    glm::vec4 right;     // xyz area width axis, w shadow texel (cm)
    glm::mat4 shadow;    // world to the light's shadow clip space
    glm::vec4 shadowRect; // atlas uv offset xy, scale zw; zw 0 without a shadow
    glm::vec4 shadowDepth; // LightDraw::shadowDepth
};
static_assert(sizeof(GpuLight) == 176, "matches GpuLight in mesh.slang");

/** The light buffer's first entry, ahead of the lights: the frame's fog. GpuLight sized, so the lights stay aligned. */
struct GpuFrame
{
    glm::vec4 fogColor;  // rgb, w density per cm (0 off)
    glm::vec4 fogParams; // height, falloff per cm, start, sun scatter
    glm::vec4 fogExtra;  // anisotropy, up axis (1 Y, 2 Z)
    glm::vec4 shadowing; // one past the light each traced shadow channel is for, 0 for none
    glm::vec4 worldOffset; // xyz: the render origin wrapped by kWorldPatternPeriod, for world-space patterns
    glm::vec4 reflection;  // x: 1 when the reflection pass ran this frame
    uint64_t atmosphere = 0; // GpuAtmosphere and its tables, 0 without a sky atmosphere
    uint64_t aerial = 0;     // aerial perspective froxels, 0 without them
    glm::vec4 aerialParams;  // depth of the last slice (km), cells across, slices
    uint64_t volumes = 0;    // volume.slang's half-resolution light and transmittance, 0 without volumes
    uint32_t volumeWidth = 0, volumeHeight = 0;
    uint64_t volumeParams = 0; // GpuVolume per volume, for the path tracer
    uint32_t volumeCount = 0, volumePad = 0;
    glm::vec4 pad[1];
};

/** One volume as volume.slang reads it. */
struct GpuVolume
{
    glm::mat4 worldToIndex;
    glm::vec4 dims;     // w the majorant, per cm
    glm::vec4 scatter;  // w anisotropy
    glm::vec4 absorb;
    glm::vec4 emission;
    glm::vec4 fire; // rgb tint times radiance per cm at heat 1, w Kelvin at heat 1
    uint64_t values = 0;
    uint64_t heat = 0;
};
static_assert(sizeof(GpuVolume) == 160, "matches GpuVolume in volume.slang");

/** volume.slang's volumeCS. */
struct VolumePush
{
    glm::mat4 invViewProj;
    uint64_t volumes = 0;
    uint64_t out = 0;
    uint64_t lights = 0;
    uint32_t lightCount = 0;
    uint32_t volumeCount = 0;
    glm::vec4 size;
    glm::vec4 ambient;
    glm::vec4 eye;
};

/** atmosphere.slang's aerialCS. */
struct AerialPush
{
    glm::mat4 invViewProj;
    uint64_t atmosphere = 0;
    uint64_t froxels = 0;
    glm::vec4 params;
};

/** World-space shading patterns (stylised strokes) repeat every this many cm, so they stay exact far from the origin. */
constexpr double kWorldPatternPeriod = 65536.0;
static_assert(sizeof(GpuFrame) == sizeof(GpuLight), "the light buffer's header is one light long");

constexpr uint32_t kTraceInstanceColor = 1u << 0; // reflection hits show the placement's instance colour
constexpr uint32_t kTraceBaseColorMap = 1u << 1;  // the colour multiplies in rather than replacing

/** A traced placement's mesh for rtbevel.slang and rtreflect.slang: its buffers' addresses, world matrix rows and materials. */
struct TraceInstance
{
    uint64_t vertices = 0;
    uint64_t indices = 0;
    glm::vec4 rows[3]{};
    uint64_t sections = 0; // TraceSection per material section
    uint32_t sectionCount = 0;
    uint32_t tint = 0; // instance colour, unorm rgba8: linear rgb, amount
};

/** A section's material for reflection hits; matches rtreflect.slang. */
struct TraceSection
{
    uint32_t endTriangle = 0;
    float roughness = 0.5f;
    float metallic = 0.0f;
    uint32_t flags = kTraceInstanceColor; // kTraceInstanceColor, kTraceBaseColorMap
    glm::vec4 baseColor{0.5f, 0.5f, 0.5f, 1.0f};
    glm::vec4 emissive{0.0f};
};

/** The frame's reflection settings; matches reflect_common.slang's ReflectParams. */
struct ReflectParams
{
    glm::mat4 invViewProj;
    glm::mat4 prevViewProj;
    glm::mat4 viewProj;
    glm::vec4 size;   // half extent, full extent
    glm::vec4 params; // frame seed, roughness cutoff, temporal weight, clip the history
    glm::vec4 env;    // rotation cos/sin, intensity, Z-up
    glm::vec4 extra;  // light saturation, inverse of last frame's exposure, reach (cm), hi-Z levels
    uint64_t instances = 0;
    uint64_t lights = 0;
    uint32_t lightCount = 0;
    uint32_t traceShadows = 0;
    uint32_t pad[2]{};
};

struct ReflectPush
{
    uint64_t params = 0;
    uint32_t level = 0;
    uint32_t pad = 0;
};

constexpr uint32_t kMaxHizLevels = 12;
constexpr VkFormat kReflectFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
/** GPU timestamps per frame: start, before and after the prepass and AO, end, then a pair per optional pass. */
constexpr uint32_t kTimestamps = 12;
constexpr uint32_t kTimeReflect = 4, kTimeFlare = 6, kTimeDof = 8, kTimeMotionBlur = 10;

/** Shadow maps share one atlas of 2 by 2 tiles; lights past four cast none. */
constexpr uint32_t kShadowAtlas = 4096;
/** The instance mask shadow rays trace with, as rtshadow.slang and pathtrace.slang have it. */
constexpr uint32_t kShadowRayMask = 0x80;
constexpr uint32_t kShadowTile = 2048;
constexpr uint32_t kMaxLights = 256;

constexpr uint32_t kMaxBloomLevels = 6;
/** What the compose pass can read: the scene, either temporal history, or the viewport film pass's output. */
constexpr int kComposeInputs = 4;
constexpr uint32_t kBloomSets = kComposeInputs + 2 * (kMaxBloomLevels - 1); // first level per compose input, then the rest down, then up
constexpr VkFormat kBloomFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

/**
 * Sub-pixel camera offset for sample i of the temporal sequence, in pixels: none for the first, so a single frame matches
 * an unjittered one, then Halton (2, 3) points around the pixel centre.
 */
glm::vec2 jitterOffset(uint32_t i)
{
    if (i == 0)
        return glm::vec2(0.0f);
    auto halton = [](uint32_t n, uint32_t base) {
        float f = 1.0f, r = 0.0f;
        for (; n > 0; n /= base)
        {
            f /= float(base);
            r += f * float(n % base);
        }
        return r;
    };
    return {halton(i, 2) - 0.5f, halton(i, 3) - 0.5f};
}

/** Point i of the aperture sequence on the unit disc, or on a regular polygon of `blades` sides (3 or more). */
glm::vec2 apertureSample(uint32_t i, int blades, float rotation)
{
    auto halton = [](uint32_t n, uint32_t base) {
        float f = 1.0f, r = 0.0f;
        for (; n > 0; n /= base)
        {
            f /= float(base);
            r += f * float(n % base);
        }
        return r;
    };
    const float u = halton(i + 1, 5), w = halton(i + 1, 7);
    constexpr float kTau = 6.28318531f;
    if (blades < 3)
    {
        // Concentric (Shirley) mapping keeps the sequence's spacing on the disc.
        const float a = 2.0f * u - 1.0f, b = 2.0f * w - 1.0f;
        if (a == 0.0f && b == 0.0f)
            return glm::vec2(0.0f);
        const float r = std::abs(a) > std::abs(b) ? a : b;
        const float phi = std::abs(a) > std::abs(b) ? 0.785398f * (b / a) : 1.570796f - 0.785398f * (a / b);
        return r * glm::vec2(std::cos(phi), std::sin(phi));
    }
    // A triangle of the polygon by u, then a uniform point in it.
    const float sector = std::floor(u * float(blades));
    const float t = u * float(blades) - sector;
    const float a0 = (sector / float(blades)) * kTau + glm::radians(rotation), a1 = a0 + kTau / float(blades);
    float s1 = std::sqrt(t), s2 = w;
    return s1 * (1.0f - s2) * glm::vec2(std::cos(a0), std::sin(a0)) + s1 * s2 * glm::vec2(std::cos(a1), std::sin(a1));
}

struct PostPush
{
    glm::vec4 size;
    glm::vec4 params; // Kuwahara on, radius
};

/** One ink.slang Line Set. */
struct InkSetGpu
{
    uint32_t types;
    float creaseCos, depthStep, width, innerWidth, lightWidth, taperDistance, taperMin;
    glm::vec4 color;
    float surface, darken, wobble, wobbleScale;
    uint32_t flags;
    float maxWidth;
    uint32_t pad[2];
};
static_assert(sizeof(InkSetGpu) == 80, "matches InkSet in ink.slang");

/** ink.slang's per instance and per material slot entry. */
struct InkEntryGpu
{
    uint32_t sets = ~0u;
    uint32_t color = 0; // rgba8, a its mix
    float width = 1.0f;
    uint32_t pad = 0;
};

struct InkPush
{
    glm::mat4 invProj;
    glm::vec4 size;
    uint64_t sets = 0, instances = 0, materials = 0;
    uint32_t instanceCount = 0, setCount = 0;
    glm::vec4 light;
    glm::vec4 params;
};

/** Material slots in ink.slang's table: the id keeps 11 bits for them, and 0 is no material. */
constexpr uint32_t kInkMaterialSlots = 2048;
constexpr VkFormat kInkIdFormat = VK_FORMAT_R32_UINT;

struct ExternalPush
{
    glm::vec4 size;   // image extent, then its inverse
    glm::vec4 projZ;  // proj[2][2], proj[3][2], proj[2][3], proj[3][3]: view-space z to clip z and w
    glm::vec4 params; // x: 1 when there is depth (2 for window depth), y: rows bottom up, z: premultiplied, w: colour multiplier
    glm::vec4 unproject;
};

struct WirePush
{
    glm::mat4 viewProj;
    glm::vec4 depthPull{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec4 eye{0.0f}; // xyz camera position, w the draw's offset toward it (MeshDraw::drawOffset)
    uint64_t instances = 0; // as in MeshPush; each entry's color is its wire colour
    uint32_t firstInstance = 0;
    uint32_t instancePad = 0;
};
static_assert(sizeof(WirePush) == 112, "matches WirePush in wire.slang");

struct LinesPush
{
    glm::mat4 viewProj;
    glm::vec4 depthPull{1.0f, 0.0f, 0.0f, 0.0f};
};

struct PointsPush
{
    glm::mat4 viewProj;
    glm::vec4 depthPull{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec4 colors[3]{};
    glm::vec4 sizes{4.0f, 6.0f, 0.0f, 0.0f}; // device pixels: normal, selected
};
static_assert(sizeof(PointsPush) == 144, "matches PointsPush in points.slang");

struct StrandsPush
{
    glm::mat4 mvp{1.0f};
    glm::vec4 eye{0.0f};
    glm::vec4 params{1.0f, 1.0f, 1.0f, 1.0f}; // keep, width scale, exposure, pixels per unit at distance 1
    glm::vec4 upTint{0.0f, 1.0f, 0.0f, 0.0f}; // xyz object-space up, w the highlight as RGBA8 bits (0 none)
    VkDeviceAddress header = 0;               // StrandHeader: the cloud's points, segments and strands
    uint32_t frame = 0;
    float rootShade = 1.0f;
};
static_assert(sizeof(StrandsPush) == 128, "matches StrandsPush in strands.slang");

struct CloudPush
{
    glm::mat4 mvp{1.0f};
    glm::mat4 toCloud{1.0f};
    glm::vec4 color{0.8f, 0.8f, 0.8f, 2.0f};
    glm::vec4 tint{0.0f};
    glm::vec4 elevation{1.0f, 0.0f, 1.0f, 1.0f};
    VkDeviceAddress clips = 0;
    VkDeviceAddress points = 0;
    uint32_t clipCount = 0;
    uint32_t clipMode = 0;
    uint32_t colorMode = 0;
    float edl = 0.0f;
};
static_assert(sizeof(CloudPush) == 208, "matches CloudPush in pointcloud.slang");

struct SplatPush
{
    glm::mat4 mvp{1.0f};
    glm::mat4 toView{1.0f};
    glm::vec4 focal{1.0f};
    glm::vec4 eyeLocal{0.0f, 0.0f, 0.0f, 1.0f};
    glm::vec4 tint{0.0f};
    VkDeviceAddress splats = 0;
    VkDeviceAddress order = 0;
    uint32_t stride = 8;
    uint32_t shDegree = 0;
    uint32_t ortho = 0;
    float gamma = 2.2f;
};
static_assert(sizeof(SplatPush) == 208, "matches SplatPush in splat.slang");

struct EdlPush
{
    glm::mat4 invProj{1.0f};
    glm::vec4 params{1.5f, 8.0f, 0.0f, 0.0f}; // radius in pixels, samples
};



struct PointsCullPush
{
    glm::mat4 viewProj;
    glm::uvec4 grid{0}; // cells across and down, cell size in pixels, points
    glm::vec4 viewport{0.0f};
    VkDeviceAddress points = 0, cells = 0, out = 0, args = 0;
};
static_assert(sizeof(PointsCullPush) == 128, "matches CullPush in points_cull.slang");

/**
 * Clip-space z scale (x) and w factor (y) that move a point toward the camera along its own view ray by `pixels`
 * pixels' worth of world distance at its depth, leaving its screen position alone. Rasterizer depth bias never reaches
 * line primitives, and an edge in a crease loses the depth test to the faces either side of it without this.
 */
glm::vec4 depthPull(const glm::dmat4& proj, uint32_t heightPx, double pixels)
{
    // World size of one pixel: at unit distance for perspective, everywhere for orthographic.
    const double pixel = 2.0 / (std::abs(proj[1][1]) * double(std::max(heightPx, 1u)));
    const double a = proj[2][2];
    if (proj[3][3] != 0.0)
        return {1.0f, float(a * pixels * pixel), 0.0f, 0.0f};
    const double scale = 1.0 / (1.0 - std::min(pixels * pixel, 0.1));
    return {float(scale), float(a * (scale - 1.0)), 0.0f, 0.0f};
}

/** A line vertex as the line pipelines read it: float, relative to the frame's render origin. */
struct GpuLineVertex
{
    glm::vec3 pos;
    glm::vec4 color;
};

/** Copies count vertices into out as they are (overlay NDC) or, with an origin, rebased on it. */
void writeLineVertices(const LineVertex* v, GpuLineVertex* out, size_t count, const glm::dvec3* origin)
{
    const glm::dvec3 o = origin ? *origin : glm::dvec3(0.0);
    for (size_t i = 0; i < count; ++i)
        out[i] = {glm::vec3(v[i].pos - o), v[i].color};
}

/**
 * Clips a world-space line list to the view volume, with x and y given twice the view's room. The rasterizer
 * clips only z exactly, so a wide line crossing the near plane otherwise reaches it with an end far outside its guard
 * band and floods the view. Reads v (world, double) and writes only the moved ends into out, which already holds the
 * rebased copy (mapped memory is slow to read). viewProj is relative to origin. Lines wholly outside move to `behind`, a
 * point behind the camera that every view clips.
 */
void clipLineList(const LineVertex* v, GpuLineVertex* out, size_t count, const glm::dmat4& viewProj, const glm::dvec3& origin, const glm::vec3& behind)
{
    for (size_t i = 0; i + 1 < count; i += 2)
    {
        const glm::dvec3 a(v[i].pos - origin), b(v[i + 1].pos - origin);
        const glm::dvec4 ca = viewProj * glm::dvec4(a, 1.0), cb = viewProj * glm::dvec4(b, 1.0);
        // Inside where each is >= 0: the x and y guard planes, the far plane (reversed-Z z >= 0) and the near one (z <= w).
        auto planes = [](const glm::dvec4& c) {
            constexpr double kGuard = 2.0;
            return std::array<double, 6>{kGuard * c.w + c.x, kGuard * c.w - c.x, kGuard * c.w + c.y, kGuard * c.w - c.y, c.z, c.w - c.z};
        };
        const std::array<double, 6> da = planes(ca), db = planes(cb);
        double t0 = 0.0, t1 = 1.0;
        for (size_t k = 0; k < da.size() && t0 <= t1; ++k)
        {
            if (da[k] < 0.0 && db[k] < 0.0)
                t0 = 2.0;
            else if (da[k] < 0.0)
                t0 = std::max(t0, da[k] / (da[k] - db[k]));
            else if (db[k] < 0.0)
                t1 = std::min(t1, da[k] / (da[k] - db[k]));
        }
        if (t0 > t1)
        {
            out[i].pos = out[i + 1].pos = behind;
            continue;
        }
        if (t0 > 0.0)
            out[i].pos = glm::vec3(glm::mix(a, b, t0));
        if (t1 < 1.0)
            out[i + 1].pos = glm::vec3(glm::mix(a, b, t1));
    }
}

struct ImagePlanePush
{
    glm::mat4 viewProj;
    glm::vec4 corners[4];
    glm::vec4 uv[2]; // per corner: xy, zw
    glm::vec4 params; // opacity, brightness, contrast, grayscale
    glm::vec4 texel;
    glm::vec4 outline; // rgb: line color, display-encoded; w: 1 for outline mode
    glm::vec4 key;     // rgb: background to clear, display-encoded; w: tolerance, 0 for none
    glm::vec4 tint;    // rgb: flat color, display-encoded; w: 1 to use it
};
static_assert(sizeof(ImagePlanePush) == 240, "matches ImagePlanePush in imageplane.slang");

struct AllocatedBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
};

struct GpuMesh
{
    AllocatedBuffer vertices, indices, edges, edgeIndices;
    uint32_t indexCount = 0;
    uint32_t edgePointCount = 0;
    uint32_t edgeIndexCount = 0; // 0 draws edges as a plain line list
    compute::Buffer edgeMask;    // RenderMesh::edgeMask, read by meshWirePS through its address
    compute::Buffer grunge;      // RenderMesh::grunge, read by meshVS through its address in the draw's grunge block
    bool sharedVertices = false; // the vertex buffer belongs to the shareVertices mesh's entry
    /** The mesh's bottom-level acceleration structure for ray-traced effects; built the first time one needs it. */
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
    compute::Buffer blasBuffer;
    VkDeviceAddress blasAddress = 0;
    bool blasStale = false; // a live mesh's vertices changed since its structure was built; refit before tracing
    std::shared_ptr<const RenderMesh> keep;
    uint64_t lastUsed = 0;
};

struct GpuPoints
{
    AllocatedBuffer buffer;
    VkDeviceAddress address = 0; // for thinning a dense cloud (points_cull.slang)
    uint32_t count = 0;
    std::shared_ptr<const PointCloud> keep;
    uint64_t lastUsed = 0;
};

/** A point cloud node's points on the GPU. */
struct GpuChunk
{
    AllocatedBuffer buffer;
    VkDeviceAddress address = 0;
    uint32_t count = 0;
    size_t bytes = 0;
    uint64_t lastUsed = 0;
    std::shared_ptr<const void> keep;
    /** A splat draw order: replaced as the camera moves, so dropped soon after its last frame. */
    bool transient = false;
};

/** Point cloud chunks kept on the GPU, least recently drawn evicted past this; a frame uploads at most kCloudUploadBytes. */
constexpr size_t kCloudBytes = size_t(1536) << 20;
constexpr size_t kCloudUploadBytes = size_t(96) << 20;

/** A strand layout on the GPU and the points last uploaded on it; the header holds the three buffers' addresses. */
struct GpuStrands
{
    AllocatedBuffer segments, strands, points, header;
    uint32_t count = 0; // segments
    uint64_t pointsKey = 0;
    std::shared_ptr<const StrandCloud> keep;
    uint64_t lastUsed = 0;
};

struct Image
{
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

struct Frame
{
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkBuffer lines = VK_NULL_HANDLE;
    VmaAllocation linesAlloc = VK_NULL_HANDLE;
    void* linesMapped = nullptr;
    size_t linesCapacity = 0;
    std::vector<AllocatedBuffer> staging; // texture uploads recorded into this frame, freed once its fence signals
    compute::Buffer table;       // bindless texture table, written before the frame is recorded
    compute::Buffer instances;   // GpuInstance per mesh placement, written before the frame is recorded
    compute::Buffer lights;      // GpuLight per light
    compute::Buffer cloudClips;  // the frame's point cloud clip boxes, eye-relative world to box (mat4 each)
    compute::Buffer tlasInstances; // the scene's placements for its top-level acceleration structure
    compute::Buffer traceTable;    // TraceInstance per placement, by its custom index, then their TraceSections
    compute::Buffer reflectParams; // ReflectParams for this frame's reflection passes
    compute::Buffer flareParams;   // FlareParams for this frame's lens flare
    compute::Buffer composeParams; // ComposeParams for this frame's compose pass
    compute::Buffer ink;           // ink.slang's Line Sets, instance entries and material entries
    compute::Buffer filmParams;    // FilmParams for this frame's depth of field and motion blur
    compute::Buffer atmosphere;    // the sky atmosphere's header and tables (packAtmosphere)
    compute::Buffer aerial;        // aerial perspective froxels written by atmosphere.slang
    std::optional<AtmosphereSettings> atmosphereTables; // the settings the tables in atmosphere were built for
    compute::Buffer volumeParams; // GpuVolume per volume
    compute::Buffer volumeOut;    // volume.slang's half-resolution result
    std::vector<compute::Buffer> scratch; // acceleration structure builds' scratch, freed with the staging
    vt::Feedback feedback;       // virtual texture page requests, read once the fence signals
    // GPU timestamps: frame start, before and after ambient occlusion, frame end.
    VkQueryPool timestamps = VK_NULL_HANDLE;
    bool timed = false, aoTimed = false, reflectTimed = false, flareTimed = false, dofTimed = false, motionBlurTimed = false;
    /** Dense component dots thinned to one per screen cell (points_cull.slang): cell grids, kept points, draw counts. */
    compute::Buffer pointCells, pointOut, pointArgs;
    /** Secondary command buffers the section draws record into on worker threads; a pool each, so no two threads share one. */
    struct Chunk
    {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
    };
    std::vector<Chunk> chunks;
    /** A streamed texture's replaced image, bindless slot and descriptor sets, freed with the staging once the frame is done. */
    std::vector<Image> retiredImages;
    std::vector<uint32_t> retiredSlots;
    std::vector<VkDescriptorSet> retiredSets;
};

struct Viewport
{
    uintptr_t window = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_SRGB;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> rendered; // per swapchain image
    Image color;                       // MSAA target, resolved into the swapchain image; none at one sample
    Image depth;
    // Ambient occlusion: single-sample prepass, raw GTAO, denoised result sampled by the mesh pass.
    Image aoDepth, aoNormal, aoRaw, aoFinal;
    VkDescriptorSet gtaoSet = VK_NULL_HANDLE, denoiseSet = VK_NULL_HANDLE, aoSampleSet = VK_NULL_HANDLE;
    // Viewport post: the scene resolved here, then filtered into the frame with the prepass depth and normals.
    Image postColor;
    VkDescriptorSet postSet = VK_NULL_HANDLE;
    /** Ink: the prepass's instance and material ids, then the line edges between pixels; made when first drawn. */
    Image inkId, inkEdge;
    VkDescriptorSet inkSet = VK_NULL_HANDLE;
    /** Point clouds drawn on their own for eye-dome lighting, single-sampled; edlSet reads them in the shading pass. */
    Image cloudColor, cloudDepth;
    VkDescriptorSet edlSet = VK_NULL_HANDLE;
    // The scene target (MSAA, resolved into scene), its resolved depth, and the temporal history read by the compose pass.
    Image sceneMs, scene, sceneDepth;
    std::array<Image, 2> history;
    VkDescriptorSet taaSets[2][2]{};  // writes history[i] from history[1 - i]; [1] reads aoDepth (single-sample fast AO)
    VkDescriptorSet composeSets[kComposeInputs]{}; // reads scene, history[0], history[1], film[0]
    int historyIndex = 0;             // the one written last
    bool historyValid = false;
    /** Frames blended into the history since the view last changed, and the next sample of the jitter sequence. */
    uint32_t accumulated = 0, jitterIndex = 0;
    glm::dmat4 prevViewProj{1.0}, prevView{1.0}, prevProj{1.0};
    glm::dvec3 prevOrigin{0.0}; // the render origin prevViewProj is relative to
    uint64_t submitted = 0, renderingSerial = 0, drawnSerial = 0; // submit count, the one being drawn, the one drawn last
    uint64_t uploadEpoch = 0;                                        // Impl::uploadEpoch when the last frame was drawn
    // Post: the bloom chains (half resolution, a view per level), the auto exposure histogram and its eased state.
    Image bloomDown, bloomUp, histogram, exposureState;
    std::vector<VkImageView> bloomDownViews, bloomUpViews;
    uint32_t bloomLevels = 0;
    VkDescriptorSet bloomSets[kBloomSets]{};
    VkDescriptorSet exposureSets[kComposeInputs]{}; // reading scene, history[0], history[1], film[0]
    bool postImagesReady = false;      // moved out of UNDEFINED into GENERAL
    bool exposureValid = false;
    uint64_t lutKey = 0;               // the LUT the compose sets point at
    uint64_t viewLutKey = 0;           // the OCIO view LUT the compose sets point at
    Image curves;                      // grading curves, GradeCurves::kSize by kRows, read by the compose sets
    uint64_t curvesKey = 0;            // GradeCurves::key of what curves holds; 0 before its first upload
    std::chrono::steady_clock::time_point lastExposure{};
    bool wantsMore = false;
    /** Still accumulating with no new state: the next of those frames draws at convergeAt, one per display refresh. */
    bool converging = false;
    std::chrono::steady_clock::time_point convergeAt{};
    std::chrono::duration<double> refreshInterval{1.0 / 60.0};
    std::chrono::steady_clock::time_point refreshCheck{}; // the monitor's rate is read again after this, as windows move
    /** A new state waits until this to draw, which holds the view to its frame cap. */
    std::chrono::steady_clock::time_point drawAt{};
    bool vsync = false; // the present mode the swapchain was made with
    VkDescriptorSet rtaoSet = VK_NULL_HANDLE, bevelSet = VK_NULL_HANDLE, shadowSet = VK_NULL_HANDLE;
    VkDescriptorSet volumeSet = VK_NULL_HANDLE; // binding 0: the prepass depth, for volume.slang
    uint64_t rtaoGeneration = 0, bevelGeneration = 0, shadowGeneration = 0; // Impl::tlasGeneration the sets point at
    Image bevel;    // rounded normals from the bevel pass
    Image rtShadow; // traced visibility, a channel per light
    /** Reflections: nearest depth per cell (hiZ), this frame's trace, the temporal history and the filtered result (half resolution). */
    Image hiz, reflectRaw, reflectOut;
    std::array<Image, 2> reflectHistory;
    std::vector<VkImageView> hizViews;
    uint32_t hizLevels = 0;
    VkDescriptorSet hizSets[kMaxHizLevels]{};
    VkDescriptorSet reflectTraceSets[3]{};    // last frame's colour from scene, history[0], history[1]
    VkDescriptorSet reflectTemporalSets[2]{}; // writes reflectHistory[i] from reflectHistory[1 - i]
    VkDescriptorSet reflectSpatialSets[2]{};  // filters reflectHistory[i] into reflectOut
    int reflectHistoryIndex = 0;
    bool reflectHistoryValid = false, reflectImagesReady = false;
    uint32_t reflectAccumulated = 0;
    uint64_t reflectTlasGeneration = 0, reflectEnvEpoch = ~uint64_t(0);
    int lastComposeInput = -1; // the scene image the last frame composed from, which SSR reads: 0 scene, 1 + i history[i]
    float prevExposure = 1.0f; // the exposure last frame's scene image carries
    /** Lens flare: quarter-resolution bright pass and flare, and each flaring light's eased visibility. */
    Image flareBright, flareOut, flareVisibility;
    VkDescriptorSet flareSets[kComposeInputs][2]{}; // by compose input, then [1] reading aoDepth (single-sample fast AO)
    /** Viewport depth of field and motion blur: film[0] is the compose pass's fourth input, film[1] a step between the two. */
    std::array<Image, 2> film;
    VkDescriptorSet filmSets[kComposeInputs][2][2]{}; // by input, depth (as flareSets), output film image
    bool filmReady = false;
    glm::dmat4 filmPrevViewProj{1.0};
    glm::dvec3 filmPrevOrigin{0.0};
    bool filmPrevValid = false; // filmPrevViewProj holds a drawn frame's camera
    bool flareImagesReady = false;
    uint64_t dirtKey = 0; // the lens dirt image the compose sets point at
    std::array<Frame, kFramesInFlight> frames;
    int frameIndex = 0;

    int width = 0, height = 0;
    std::atomic<bool> needsRecreate = true;
    bool pending = false;
    bool acquireLater = false; // render found no swapchain image free and drew nothing
    /** A stroke is painting in a view this GPU draws slowly: its frames leave ambient occlusion and reflections out until it ends. */
    bool strokeSeen = false, easing = false;
    bool hasState = false; // nothing is drawn before the first submit
    int retries = 0;       // redraws in a row after an out-of-date swapchain
    int msaaGeneration = -1; // Impl::msaaGeneration the targets were made for
    /** The last frame submitted; the render thread draws it without copying it, so nothing changes it once submitted. */
    std::shared_ptr<FrameState> state;
    /** The frame the render thread draws (it rebases it in place). Changed under the mutex, by the render thread only. */
    std::shared_ptr<FrameState> drawing;
    /** Frames the render thread let go of, for the main thread to recycle and free. */
    std::vector<std::shared_ptr<FrameState>> retired;
    /** The replaced frame's vertex lists, for the main thread's next frame. */
    FrameState spare;
    /** The last frame's mesh draws and their batches, reused while a new frame draws the same list. Render thread only. */
    DrawList keptMeshes;
    DrawBatches keptBatches;
    bool keptShaderWire = false;
    std::vector<uint32_t> keptDynamic; // indices of the kept draws whose meshes deform
    std::vector<SectionRecord> keptRecords;
    /** The GPU meshes the kept records draw from, with the meshes they share vertices with; pointers into meshCache. */
    std::vector<GpuMesh*> keptGpuMeshes;
    /** The kept draws' material maps, each once, in the order the draws first use them, with their placeholders. */
    std::vector<std::pair<TexturePtr, uint64_t>> keptMaps;
    std::vector<TexturePtr> keptTextures;
    bool keptMapsValid = false;
    std::vector<ContactPush> keptContacts; // without viewProj; centers come from keptContactCenters
    std::vector<glm::dvec3> keptContactCenters; // world
    glm::vec2 keptContactKey{-1.0f};
    bool keptContactsValid = false;
    RecordKey keptRecordKey;
    bool keptRecordsValid = false;
    Renderer::FrameStats timing; // render thread only; copied to stats under the mutex
    Renderer::FrameStats stats;

    // Offscreen captures draw into an owned image instead of a swapchain and read it back into a host buffer.
    bool offscreen = false;
    Image offscreenTarget;
    AllocatedBuffer readback;
    void* readbackMapped = nullptr;
    bool readbackWanted = true; // false lets an offscreen frame go without copying the picture back
    bool hdrWanted = false;
    AllocatedBuffer hdrReadback, depthReadback;
    void* depthMapped = nullptr;
    /** The frame's single-sample depth after the frame pass, and its layout then, for the depth readback. */
    VkImage frameDepthImage = VK_NULL_HANDLE;
    VkImageLayout frameDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    void* hdrMapped = nullptr;
    /** The path-traced view's sums and image, made when it is first shown; pathTraced when the last frame showed it. */
    std::shared_ptr<PathTracer::View> pathTrace;
    bool pathTraced = false;
};

struct OffscreenJob
{
    FrameState state;
    int width = 0, height = 0;
    bool done = false, ok = false;
    std::vector<uint8_t> pixels;
    std::string error;
    Renderer::FrameStats timing;
    int repeat = 1;
    int samples = 1; // jittered frames averaged into the result
    /** Frames drawn in order instead of `state`, each `samples` times, all averaged into one image. */
    std::vector<FrameState> frames;
    bool hdr = false;         // also read back the scene's linear light and depth
    std::vector<float> hdrPixels; // RGBA, scene-linear (exposed), alpha coverage
    std::vector<float> depthPixels; // reversed-Z, of the last draw

    const std::string& envPath() const { return frames.empty() ? state.envPath : frames.front().envPath; }
};

std::vector<uint32_t> loadSpirv(const char* name)
{
    std::string err;
    std::vector<uint32_t> code = compute::loadSpirv(name, &err);
    if (code.empty())
        log::error("render: {}", err);
    return code;
}

/** fromDisplay in scene_color.slang: a display-linear colour as the scene target stores it, for its clear colour. */
glm::vec3 sceneFromDisplay(glm::vec3 c, float gamma)
{
    for (int i = 0; i < 3; ++i)
        c[i] = std::clamp(std::pow(std::max(c[i], 0.0f), std::max(gamma, 0.01f)), 0.0f, 1.0f);
    constexpr float start = 0.8f - 0.04f, d = 1.0f - start, desaturation = 0.15f, maxPeak = 0.9f;
    float newPeak = std::max(c.r, std::max(c.g, c.b));
    if (newPeak > maxPeak)
    {
        c *= maxPeak / newPeak;
        newPeak = maxPeak;
    }
    if (newPeak >= start)
    {
        const float peak = d * d / (1.0f - newPeak) - d + start;
        const float g = 1.0f - 1.0f / (desaturation * (peak - newPeak) + 1.0f);
        c = glm::max((c - g * newPeak) / (1.0f - g), glm::vec3(0.0f)) * (peak / newPeak);
    }
    const float y = std::min(c.r, std::min(c.g, c.b));
    float offset = 0.04f;
    if (y < 0.04f)
    {
        const float x = std::sqrt(std::max(y, 0.0f) / 6.25f);
        offset = x - 6.25f * x * x;
    }
    c += offset;
    return c / (1.0f + std::max(c.r, std::max(c.g, c.b)));
}

glm::vec3 srgbToLinear(glm::vec3 c)
{
    for (int i = 0; i < 3; ++i)
        c[i] = c[i] <= 0.04045f ? c[i] / 12.92f : std::pow((c[i] + 0.055f) / 1.055f, 2.4f);
    return c;
}
} // namespace

struct Renderer::Impl
{
    VulkanContext vk;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool quit = false;
    bool started = false;

    std::map<ViewportId, std::unique_ptr<Viewport>> viewports; // guarded by mutex for add/remove/state
    std::vector<ViewportId> toRemove;
    std::condition_variable removed;
    std::deque<std::shared_ptr<OffscreenJob>> offscreenJobs; // guarded by mutex
    std::condition_variable offscreenDone;
    struct QueuedTask
    {
        GpuTask step;
        std::promise<void> done;
    };
    std::deque<std::unique_ptr<QueuedTask>> tasks; // guarded by mutex
    std::vector<std::function<void(VulkanContext&)>> stopHooks;
    ViewportId nextId = 1;

    VkPipelineLayout gridLayout = VK_NULL_HANDLE, linesLayout = VK_NULL_HANDLE, overlayTrisLayout = VK_NULL_HANDLE;
    VkPipeline gridPipeline = VK_NULL_HANDLE, linesPipeline = VK_NULL_HANDLE, overlayPipeline = VK_NULL_HANDLE;
    VkPipeline overlayTrisPipeline = VK_NULL_HANDLE;
    VkPipelineLayout meshLayout = VK_NULL_HANDLE, wireLayout = VK_NULL_HANDLE;
    VkPipeline meshPipeline = VK_NULL_HANDLE, wirePipeline = VK_NULL_HANDLE, wireXrayPipeline = VK_NULL_HANDLE;
    /** Depth only, in the frame pass: marks the wires' empty-background pixels so behind image planes leave them. */
    VkPipeline wireCoverPipeline = VK_NULL_HANDLE;
    /** wirePipeline and wireXrayPipeline in the frame pass, for wires drawn after temporal AA (wiresAfterTaa). */
    VkPipeline wireFramePipeline = VK_NULL_HANDLE, wireXrayFramePipeline = VK_NULL_HANDLE;
    /** Depth alone at the viewport's sample count, for recordSteadyDepth. */
    VkPipeline meshDepthPipeline = VK_NULL_HANDLE, heightfieldDepthPipeline = VK_NULL_HANDLE, strandsDepthPipeline = VK_NULL_HANDLE,
               cloudDepthPipeline = VK_NULL_HANDLE, splatSteadyPipeline = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, GpuMesh> meshCache; // render thread only
    std::unordered_map<uint64_t, GpuPoints> pointCache; // render thread only
    std::unordered_map<uint64_t, GpuStrands> strandCache; // render thread only
    VkPipeline strandsPipeline = VK_NULL_HANDLE;
    VkPipelineLayout strandsLayout = VK_NULL_HANDLE;
    VkPipeline cloudPipeline = VK_NULL_HANDLE;
    VkPipelineLayout cloudLayout = VK_NULL_HANDLE;
    /** Point clouds into their own target, and the eye-dome lighting pass that shades them into the scene. */
    VkPipeline cloudTargetPipeline = VK_NULL_HANDLE, edlPipeline = VK_NULL_HANDLE;
    VkPipelineLayout edlLayout = VK_NULL_HANDLE;
    VkPipeline splatPipeline = VK_NULL_HANDLE, splatDepthPipeline = VK_NULL_HANDLE;
    VkPipelineLayout splatLayout = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, GpuChunk> chunkCache; // render thread only
    size_t chunkBytes = 0;
    VkPipelineLayout pointsLayout = VK_NULL_HANDLE, pointsCullLayout = VK_NULL_HANDLE;
    VkPipeline pointsNearestPipeline = VK_NULL_HANDLE, pointsKeepPipeline = VK_NULL_HANDLE;
    /** By s.points index: where that cloud's thinned points went this frame (PointsCull), or none when it draws whole. */
    std::vector<int> frameCulledPoints;
    VkPipeline pointsPipeline = VK_NULL_HANDLE;
    uint64_t frameCounter = 0;
    VkDescriptorSetLayout atlasSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet atlasSet = VK_NULL_HANDLE;
    VkSampler linearSampler = VK_NULL_HANDLE;
    Image atlasImage;
    const OverlayAtlas* uploadedAtlas = nullptr;
    std::shared_ptr<const OverlayAtlas> atlasKeepAlive;
    VkFormat pipelineFormat = VK_FORMAT_UNDEFINED;
    int msaaGeneration = 0; // bumped whenever vk.msaa changes; viewports rebuild their targets to match
    VkPipeline volumesOverPipeline = VK_NULL_HANDLE, backgroundPipeline = VK_NULL_HANDLE, linesOnTopPipeline = VK_NULL_HANDLE, tris3dPipeline = VK_NULL_HANDLE;
    /** Lines at a set width over every surface (debug drawing's on-top lines). */
    VkPipeline linesOverPipeline = VK_NULL_HANDLE;
    VkPipelineLayout contactLayout = VK_NULL_HANDLE;
    VkPipeline contactPipeline = VK_NULL_HANDLE;
    VkPipelineLayout postLayout = VK_NULL_HANDLE;
    VkPipeline postPipeline = VK_NULL_HANDLE;
    // Ink: the id pass over the prepass depth, the edge pass, and the lines drawn into the scene.
    VkPipelineLayout inkLayout = VK_NULL_HANDLE;
    VkPipeline inkIdPipeline = VK_NULL_HANDLE, inkEdgePipeline = VK_NULL_HANDLE, inkDrawPipeline = VK_NULL_HANDLE;
    VkPipeline inkStrokePipeline = VK_NULL_HANDLE, inkHiddenPipeline = VK_NULL_HANDLE; // lines.slang triangles in the scene pass
    VkFormat sceneFormat = kSceneFormat;
    VkPipelineLayout taaLayout = VK_NULL_HANDLE, composeLayout = VK_NULL_HANDLE;
    VkPipeline taaPipeline = VK_NULL_HANDLE, composePipeline = VK_NULL_HANDLE;
    VkPipeline composeSinglePipeline = VK_NULL_HANDLE; // into postColor: one sample, no depth
    VkDescriptorSetLayout composeSetLayout = VK_NULL_HANDLE, postComputeLayout = VK_NULL_HANDLE;
    VkPipelineLayout bloomLayout = VK_NULL_HANDLE, exposureLayout = VK_NULL_HANDLE;
    VkPipeline bloomDownPipeline = VK_NULL_HANDLE, bloomUpPipeline = VK_NULL_HANDLE;
    VkPipeline histogramPipeline = VK_NULL_HANDLE, averagePipeline = VK_NULL_HANDLE;
    /** Colour lookup tables by Lut3D::key, and the identity bound while there is none. */
    std::unordered_map<uint64_t, Image> luts;
    Image identityLut;
    /** Bumped by every mesh, texture or environment upload: a frame drawn after one may differ from the history. */
    uint64_t uploadEpoch = 0;

    // Image-based lighting. The set always holds valid images (a black placeholder until the first environment).
    VkDescriptorSetLayout envSetLayout = VK_NULL_HANDLE;
    /** Depth from each shadow-casting light, a tile each, sampled through the environment set. */
    Image shadowAtlas;
    VkSampler shadowSampler = VK_NULL_HANDLE;
    VkPipeline shadowPipeline = VK_NULL_HANDLE;
    /** The scene's top-level acceleration structure, rebuilt in place each frame that traces; bigger when it outgrows it. */
    VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;
    compute::Buffer tlasBuffer, tlasScratch;
    uint32_t tlasCapacity = 0;
    uint64_t tlasGeneration = 0;
    VkDescriptorSetLayout rtaoSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout rtaoLayout = VK_NULL_HANDLE;
    VkPipeline rtaoPipeline = VK_NULL_HANDLE;
    VkPipelineLayout bevelLayout = VK_NULL_HANDLE;
    VkPipeline bevelPipeline = VK_NULL_HANDLE;
    VkPipelineLayout rtShadowLayout = VK_NULL_HANDLE;
    VkPipeline rtShadowPipeline = VK_NULL_HANDLE;
    /** The lights whose shadows this frame traces instead of shadow maps (one past each index), a mask channel each. */
    std::vector<uint32_t> frameRtLights;
    bool frameRtShadow = false;
    /** The frame's placements' meshes for the bevel pass, and whether it ran (the mesh shader reads its result then). */
    VkDeviceAddress frameTraceTable = 0;
    bool frameBevel = false;
    Image blackBevel; // bound where no bevel pass ran
    /** The frame's lights on the GPU, and the shadow tiles to draw: tile index and the light's view-projection. */
    VkDeviceAddress frameLightAddress = 0;
    VkDeviceAddress frameAtmosphereAddress = 0, frameAerialAddress = 0;
    VkDeviceAddress frameVolumeOut = 0, frameVolumeParams = 0;
    uint32_t frameVolumeCount = 0, frameVolumeWidth = 0, frameVolumeHeight = 0;
    VkPipelineLayout volumeLayout = VK_NULL_HANDLE;
    VkPipeline volumePipeline = VK_NULL_HANDLE;
    bool volumesTried = false;
    /** The environment's average light (its first SH band), what volumes take as ambient. */
    glm::vec3 envAmbient{0.3f};
    /** Density grids on the GPU by their values' identity, kept while frames use them. */
    struct VolumeGrid
    {
        std::shared_ptr<const std::vector<float>> values;
        compute::Buffer buffer;
        uint64_t lastFrame = 0;
    };
    std::map<const std::vector<float>*, VolumeGrid> volumeGrids;
    VkPipelineLayout aerialLayout = VK_NULL_HANDLE;
    VkPipeline aerialPipeline = VK_NULL_HANDLE;
    /** The sky atmosphere's tables, rebuilt on the render thread when its settings change. */
    std::optional<AtmosphereSettings> atmosphereLutSettings;
    AtmosphereLuts atmosphereLuts;
    uint32_t frameLightCount = 0;
    struct ShadowView
    {
        uint32_t tile = 0;
        glm::mat4 viewProj{1.0f};
        /** A ray traced light's tile: the meshes are in its traced shadows, so only the heightfields draw here. */
        bool heightfieldsOnly = false;
    };
    std::vector<ShadowView> frameShadows;
    VkDescriptorSet envSet = VK_NULL_HANDLE;
    VkSampler envSampler = VK_NULL_HANDLE;
    Image envCube, brdfLut;
    AllocatedBuffer envUniforms;
    float envMaxLod = 0.0f;
    bool envLoaded = false;
    // Worker that builds environments; guarded by mutex.
    std::thread envWorker;
    bool envBusy = false;
    std::optional<std::string> envRequested;
    std::unique_ptr<EnvironmentData> envReady;
    // The last built environment's CPU probe, read by the main thread for overlay contrast.
    mutable std::mutex probeMutex;
    std::string probePath;
    std::shared_ptr<const EnvProbe> probe;

    // Material textures, uploaded through the frame's own command buffer with mips blitted on the GPU. Render thread only.
    struct GpuTexture
    {
        Image image; // owned; empty for a GPU image
        VkImageView view = VK_NULL_HANDLE;
        TexturePtr keep; // a GPU image's texture, kept alive while descriptors point at it
        uint32_t slot = kNoSlot; // index in the bindless array
        uint64_t lastUsed = 0;
    };
    struct MaterialSet
    {
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint64_t lastUsed = 0;
    };
    std::unordered_map<uint64_t, GpuTexture> textures;
    // Streamed textures (TextureImage::stream): the levels resident in `textures` and the ones asked for. Render thread only.
    struct StreamResidency
    {
        TexturePtr texture;
        int resident = -1;  // finest level uploaded, -1 for none
        int requested = -1; // level a read is running for
        int wanted = 0;     // finest level a recent frame showed
        uint64_t wantedFrame = 0;
        uint64_t coarserSince = 0; // since when a coarser level would do
    };
    std::unordered_map<uint64_t, StreamResidency> streamed;
    std::unordered_map<uint64_t, float> uvDensities; // by RenderMesh key
    std::unique_ptr<streaming::Loader> streamLoader;
    bool frameOffscreen = false;
    /** Each streamed texture's finest level the frame being prepared shows, by key. */
    std::unordered_map<uint64_t, int> frameWanted;
    std::map<std::array<uint64_t, kMaterialBindings>, MaterialSet> materialSets; // base color, normal, ORM, emissive, stroke keys
    VkDescriptorSetLayout materialSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool materialPool = VK_NULL_HANDLE;
    VkSampler materialSampler = VK_NULL_HANDLE;
    std::unordered_map<VkFormat, bool> blittable;
    bool warnedPool = false;
    // Bindless materials: every texture holds a slot of one runtime array (set 1 of the mesh layout), and each frame
    // writes a table the shader reads through push constants, mapping a material's maps (and UDIM tiles) to slots.
    bool bindless = false;
    VkDescriptorSetLayout bindlessLayout = VK_NULL_HANDLE;
    VkDescriptorPool bindlessPool = VK_NULL_HANDLE;
    VkDescriptorSet bindlessSet = VK_NULL_HANDLE;
    uint32_t bindlessCapacity = 0, nextSlot = 0;
    std::vector<uint32_t> freeSlots;
    bool warnedSlots = false, warnedTable = false;
    // The frame being recorded: its table, the handle of each (texture, placeholder) pair in it, and its address.
    std::vector<uint32_t> frameTable;
    std::map<std::pair<uint64_t, uint64_t>, uint32_t> frameHandles;
    /** Style block offsets in the frame's table per (draw, material slot), for slots with a stylised shading model. */
    std::map<std::pair<const void*, uint32_t>, uint32_t> frameStyles; // by MeshDraw or HeightfieldDraw, and slot
    /** (draw, slot) pairs whose style block is followed by a grunge block. */
    std::set<std::pair<const void*, uint32_t>> frameGrunge;
    /** Grunge blocks' address words in the frame's table and the RenderMesh key whose buffer they point at, filled once meshes upload. */
    std::vector<std::pair<uint32_t, uint64_t>> grungePatches;
    VkDeviceAddress frameTableAddress = 0;
    /** The frame's mesh draws grouped for instancing, and the address of their instance buffer (0 if it failed). */
    DrawBatches frameBatches;
    /** The frame's shaded sections, ready to record; the viewport's kept list. */
    std::vector<SectionRecord> offscreenRecords;
    std::vector<SectionRecord>* frameRecords = &offscreenRecords;
    PathTracer pathTracer;
    /** Per instance of the scene's top-level structure, the shaded batch it places, its colour and its trace table entry. */
    std::vector<uint32_t> frameTlasBatches;
    std::vector<glm::vec4> frameTlasTints;
    std::vector<TraceInstance> frameTraceInstances;
    /** Bumped whenever a bottom-level structure is built or refit: traced geometry changed. */
    uint64_t blasEpoch = 0;
    uint64_t meshEvictions = 0, meshUploads = 0;
    /** The cull mode emitSection last set and on which command buffer; reset whenever a pipeline is bound, which may fix it. */
    VkCommandBuffer cullCmd = VK_NULL_HANDLE;
    VkCullModeFlags cullMode = 0;
    VkDeviceAddress frameInstanceAddress = 0;
    /** Mesh draw calls and placements recorded this frame, for FrameStats. */
    uint64_t frameMeshDraws = 0, frameMeshInstances = 0;
    /** The frame draws a virtual texture map: it writes feedback. */
    bool frameUsesVt = false;
    VkPipeline meshBlendPipeline = VK_NULL_HANDLE;
    /** meshPS with the wire drawn over it (meshWirePS); null without fragment shader barycentrics, and wires draw as lines. */
    VkPipeline meshWirePipeline = VK_NULL_HANDLE, meshWireBlendPipeline = VK_NULL_HANDLE;
    /** meshPipeline and meshWirePipeline for lean sections (SectionRecord::lean). */
    VkPipeline meshLeanPipeline = VK_NULL_HANDLE, meshWireLeanPipeline = VK_NULL_HANDLE;
    /** The plain variants (SectionRecord::plain), by [wire][lean]. */
    VkPipeline meshPlainPipelines[2][2]{};
    /** This frame has no lights, fog, sky, volumes or traced reflections. */
    bool framePlain = false;

    /** The pipeline an opaque section draws with. */
    VkPipeline opaquePipeline(const SectionRecord& r, bool wire) const
    {
        if (framePlain && r.plain && meshPlainPipelines[wire][r.lean])
            return meshPlainPipelines[wire][r.lean];
        if (const VkPipeline lean = r.lean ? (wire ? meshWireLeanPipeline : meshLeanPipeline) : VK_NULL_HANDLE)
            return lean;
        return wire ? meshWirePipeline : meshPipeline;
    }
    // Image planes sample through set 0 of their layout, a material set holding the image as its base color.
    VkPipelineLayout imagePlaneLayout = VK_NULL_HANDLE;
    VkPipeline imageOverPipeline = VK_NULL_HANDLE, imageDepthPipeline = VK_NULL_HANDLE, imageBlendPipeline = VK_NULL_HANDLE;
    VkPipeline imageBehindPipeline = VK_NULL_HANDLE;
    /** An external image's depth alone, in the scene pass, so wires hide behind its surfaces. */
    VkPipeline externalDepthPipeline = VK_NULL_HANDLE;
    /** The heightfield draw path: terrains drawn from their heights, in the prepass and the scene pass. */
    HeightfieldRenderer heightfields; // render thread only
    /** The composed scene over what the frame pass already holds (an external image), by the scene's coverage. */
    VkPipeline composeOverPipeline = VK_NULL_HANDLE;
    /** The grid in display space, over an external renderer's image in the frame pass. */
    VkPipeline gridFramePipeline = VK_NULL_HANDLE;
    VkPipelineLayout externalLayout = VK_NULL_HANDLE;
    VkPipeline externalPipeline = VK_NULL_HANDLE;

    // Ambient occlusion. Set 2 of the mesh layout holds the AO texture; whiteAoSet stands in while AO is off.
    VkDescriptorSetLayout aoSampleLayout = VK_NULL_HANDLE, aoComputeLayout = VK_NULL_HANDLE;
    VkDescriptorPool aoPool = VK_NULL_HANDLE;
    VkSampler pointSampler = VK_NULL_HANDLE;
    Image whiteAo;
    VkDescriptorSet whiteAoSet = VK_NULL_HANDLE;
    VkPipelineLayout aoLayout = VK_NULL_HANDLE;
    VkPipeline gtaoPipeline = VK_NULL_HANDLE, denoisePipeline = VK_NULL_HANDLE, prepassPipeline = VK_NULL_HANDLE;
    VkPipelineLayout aoApplyLayout = VK_NULL_HANDLE;
    VkPipeline aoApplyPipeline = VK_NULL_HANDLE; // fast AO: multiplies the frame by aoFinal

    // ---------------------------------------------------------------- resources

    Image createImage(VkFormat format, VkImageUsageFlags usage, VkExtent2D extent, VkSampleCountFlagBits samples, VkImageAspectFlags aspect)
    {
        Image img;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = format;
        ici.extent = {extent.width, extent.height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = samples;
        ici.usage = usage;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        vmaCreateImage(vk.allocator, &ici, &aci, &img.image, &img.alloc, nullptr);

        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = img.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = {aspect, 0, 1, 0, 1};
        vkCreateImageView(vk.device, &vci, nullptr, &img.view);
        return img;
    }

    void destroyImage(Image& img)
    {
        if (img.view)
            vkDestroyImageView(vk.device, img.view, nullptr);
        if (img.image)
            vmaDestroyImage(vk.allocator, img.image, img.alloc);
        img = {};
    }

    void destroySwapchain(Viewport& v)
    {
        if (v.offscreen)
        {
            v.views.clear();
            destroyImage(v.offscreenTarget);
            if (v.readback.buffer)
                vmaDestroyBuffer(vk.allocator, v.readback.buffer, v.readback.alloc);
            if (v.hdrReadback.buffer)
                vmaDestroyBuffer(vk.allocator, v.hdrReadback.buffer, v.hdrReadback.alloc);
            if (v.depthReadback.buffer)
                vmaDestroyBuffer(vk.allocator, v.depthReadback.buffer, v.depthReadback.alloc);
            v.readback = {};
            v.hdrReadback = {};
            v.depthReadback = {};
            v.depthMapped = nullptr;
            v.readbackMapped = nullptr;
            v.hdrMapped = nullptr;
        }
        for (VkImageView view : v.views)
            vkDestroyImageView(vk.device, view, nullptr);
        for (VkSemaphore s : v.rendered)
            vkDestroySemaphore(vk.device, s, nullptr);
        v.views.clear();
        v.rendered.clear();
        v.images.clear();
        destroyImage(v.color);
        destroyImage(v.depth);
        for (Image* img : {&v.aoDepth, &v.aoNormal, &v.aoRaw, &v.aoFinal, &v.bevel, &v.rtShadow, &v.postColor, &v.inkId, &v.inkEdge, &v.cloudColor, &v.cloudDepth, &v.sceneMs, &v.scene, &v.sceneDepth, &v.history[0], &v.history[1],
                           &v.bloomDown, &v.bloomUp, &v.histogram, &v.exposureState, &v.hiz, &v.reflectRaw, &v.reflectOut, &v.reflectHistory[0],
                           &v.reflectHistory[1], &v.curves, &v.flareBright, &v.flareOut, &v.flareVisibility, &v.film[0], &v.film[1]})
            destroyImage(*img);
        for (std::vector<VkImageView>* views : {&v.bloomDownViews, &v.bloomUpViews, &v.hizViews})
        {
            for (VkImageView view : *views)
                vkDestroyImageView(vk.device, view, nullptr);
            views->clear();
        }
        v.historyValid = false;
        v.postImagesReady = false;
        v.exposureValid = false;
        v.reflectHistoryValid = false;
        v.reflectImagesReady = false;
        v.lastComposeInput = -1;
    }

    bool createOffscreenTargets(Viewport& v)
    {
        LILA_ZONE();

        vkDeviceWaitIdle(vk.device);
        destroySwapchain(v);
        VkExtent2D extent{uint32_t(v.width), uint32_t(v.height)};
        v.format = pipelineFormat != VK_FORMAT_UNDEFINED ? pipelineFormat : VK_FORMAT_B8G8R8A8_SRGB;
        v.extent = extent;
        v.offscreenTarget = createImage(v.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, extent,
                                        VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!v.offscreenTarget.image || !v.offscreenTarget.view)
            return false;
        v.images = {v.offscreenTarget.image};
        v.views = {v.offscreenTarget.view};

        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = VkDeviceSize(extent.width) * extent.height * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(vk.allocator, &bci, &aci, &v.readback.buffer, &v.readback.alloc, &info) != VK_SUCCESS)
            return false;
        v.readbackMapped = info.pMappedData;
        if (v.hdrWanted)
        {
            bci.size = VkDeviceSize(extent.width) * extent.height * 8;
            if (vmaCreateBuffer(vk.allocator, &bci, &aci, &v.hdrReadback.buffer, &v.hdrReadback.alloc, &info) != VK_SUCCESS)
                return false;
            v.hdrMapped = info.pMappedData;
            bci.size = VkDeviceSize(extent.width) * extent.height * 4;
            if (vmaCreateBuffer(vk.allocator, &bci, &aci, &v.depthReadback.buffer, &v.depthReadback.alloc, &info) != VK_SUCCESS)
                return false;
            v.depthMapped = info.pMappedData;
        }

        if (vk.msaa != VK_SAMPLE_COUNT_1_BIT)
            v.color = createImage(v.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, extent, vk.msaa,
                                  VK_IMAGE_ASPECT_COLOR_BIT);
        v.msaaGeneration = msaaGeneration;
        v.depth = createImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, extent,
                              vk.msaa, VK_IMAGE_ASPECT_DEPTH_BIT);
        createAoImages(v, extent);
        createSceneTargets(v, extent);
        if (pipelineFormat != v.format)
            createPipelines(v.format);
        return true;
    }

    std::optional<VkSurfaceFormatKHR> surfaceFormat(VkSurfaceKHR surface) const
    {
        uint32_t fn = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physical, surface, &fn, nullptr);
        if (fn == 0)
            return std::nullopt;
        std::vector<VkSurfaceFormatKHR> formats(fn);
        vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physical, surface, &fn, formats.data());
        VkSurfaceFormatKHR chosen = formats[0];
        for (auto& f : formats)
            if (f.format == VK_FORMAT_B8G8R8A8_SRGB && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                chosen = f;
        return chosen;
    }

    bool createSwapchain(Viewport& v)
    {
        LILA_ZONE();

        if (v.offscreen)
            return createOffscreenTargets(v);
        vkDeviceWaitIdle(vk.device);
        VkSurfaceCapabilitiesKHR caps{};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.physical, v.surface, &caps) != VK_SUCCESS)
            return false;
        VkExtent2D extent = caps.currentExtent;
        if (extent.width == UINT32_MAX)
            extent = {std::clamp(uint32_t(v.width), caps.minImageExtent.width, caps.maxImageExtent.width),
                      std::clamp(uint32_t(v.height), caps.minImageExtent.height, caps.maxImageExtent.height)};
        if (extent.width == 0 || extent.height == 0)
            return false;

        const std::optional<VkSurfaceFormatKHR> found = surfaceFormat(v.surface);
        if (!found)
        {
            log::error("render: the window surface offers no formats");
            return false;
        }
        const VkSurfaceFormatKHR chosen = *found;

        VkSwapchainKHR old = v.swapchain;
        destroySwapchain(v);

        VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        sci.surface = v.surface;
        sci.minImageCount = std::max(caps.minImageCount, 3u);
        if (caps.maxImageCount)
            sci.minImageCount = std::min(sci.minImageCount, caps.maxImageCount);
        sci.imageFormat = chosen.format;
        sci.imageColorSpace = chosen.colorSpace;
        sci.imageExtent = extent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        sci.preTransform = caps.currentTransform;
        sci.compositeAlpha = opaqueCompositeAlpha(caps.supportedCompositeAlpha);
        sci.presentMode = presentMode(v.surface, v.vsync);
        sci.clipped = VK_TRUE;
        sci.oldSwapchain = old;
        if (VkResult r = vkCreateSwapchainKHR(vk.device, &sci, nullptr, &v.swapchain); r != VK_SUCCESS)
        {
            log::error("render: swapchain creation failed ({})", vkResultName(r));
            v.swapchain = VK_NULL_HANDLE;
            return false;
        }
        if (old)
            vkDestroySwapchainKHR(vk.device, old, nullptr);

        v.format = chosen.format;
        v.extent = extent;
        uint32_t n = 0;
        vkGetSwapchainImagesKHR(vk.device, v.swapchain, &n, nullptr);
        v.images.resize(n);
        vkGetSwapchainImagesKHR(vk.device, v.swapchain, &n, v.images.data());
        for (VkImage img : v.images)
        {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = img;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = v.format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView view;
            vkCreateImageView(vk.device, &vci, nullptr, &view);
            v.views.push_back(view);

            VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VkSemaphore s;
            vkCreateSemaphore(vk.device, &sem, nullptr, &s);
            v.rendered.push_back(s);
        }

        if (vk.msaa != VK_SAMPLE_COUNT_1_BIT)
            v.color = createImage(v.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, extent, vk.msaa,
                                  VK_IMAGE_ASPECT_COLOR_BIT);
        v.msaaGeneration = msaaGeneration;
        v.depth = createImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, extent,
                              vk.msaa, VK_IMAGE_ASPECT_DEPTH_BIT);
        createAoImages(v, extent);
        createSceneTargets(v, extent);

        if (pipelineFormat != v.format)
            createPipelines(v.format);
        return true;
    }

    /**
     * Command pools of removed viewports, for the next one to reuse. AMD drivers for Polaris and Vega crash in
     * vkDestroyCommandPool once a viewport has recorded into the pool, but reset it safely.
     */
    std::vector<Frame::Chunk> spareCommands, spareChunks;

    /** Called when a frame is first recorded. */
    void createCommands(Frame& f)
    {
        if (!spareCommands.empty())
        {
            f.pool = spareCommands.back().pool;
            f.cmd = spareCommands.back().cmd;
            spareCommands.pop_back();
            return;
        }
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = vk.queueFamily;
        vkCreateCommandPool(vk.device, &pci, nullptr, &f.pool);
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = f.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vkAllocateCommandBuffers(vk.device, &ai, &f.cmd);
    }

    /** With the GPU idle, and before anything the command buffers recorded is destroyed. */
    void releaseCommands(Frame& f)
    {
        if (f.pool)
        {
            vkResetCommandBuffer(f.cmd, 0);
            spareCommands.push_back({f.pool, f.cmd});
        }
        f.pool = VK_NULL_HANDLE;
        f.cmd = VK_NULL_HANDLE;
        for (const Frame::Chunk& c : f.chunks)
        {
            vkResetCommandPool(vk.device, c.pool, 0);
            spareChunks.push_back(c);
        }
        f.chunks.clear();
    }

    /** At shutdown. On AMD the pools are left for the process exit to free, for the crash above. */
    void destroySpareCommands()
    {
        constexpr uint32_t kAmd = 0x1002;
        if (vk.properties.vendorID != kAmd)
            for (const auto* spares : {&spareCommands, &spareChunks})
                for (const Frame::Chunk& c : *spares)
                    vkDestroyCommandPool(vk.device, c.pool, nullptr);
        spareCommands.clear();
        spareChunks.clear();
    }

    void initFrames(Viewport& v)
    {
        for (Frame& f : v.frames)
        {
            f.feedback.destroy(vk);
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            vkCreateFence(vk.device, &fci, nullptr, &f.fence);
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vkCreateSemaphore(vk.device, &sci, nullptr, &f.acquired);
            if (vk.properties.limits.timestampComputeAndGraphics)
            {
                VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qci.queryCount = kTimestamps;
                vkCreateQueryPool(vk.device, &qci, nullptr, &f.timestamps);
            }
        }
        v.gtaoSet = allocateSet(aoPool, aoComputeLayout);
        v.denoiseSet = allocateSet(aoPool, aoComputeLayout);
        v.volumeSet = allocateSet(aoPool, aoComputeLayout);
        v.aoSampleSet = allocateSet(aoPool, aoSampleLayout);
        v.postSet = allocateSet(aoPool, aoSampleLayout);
        v.inkSet = allocateSet(aoPool, aoSampleLayout);
        v.edlSet = allocateSet(aoPool, aoSampleLayout);
        for (auto& sets : v.taaSets)
            for (VkDescriptorSet& set : sets)
                set = allocateSet(aoPool, aoComputeLayout);
        for (VkDescriptorSet& set : v.composeSets)
            set = allocateSet(aoPool, composeSetLayout);
        for (VkDescriptorSet& set : v.bloomSets)
            set = allocateSet(aoPool, postComputeLayout);
        for (VkDescriptorSet& set : v.exposureSets)
            set = allocateSet(aoPool, postComputeLayout);
        if (rtaoSetLayout)
        {
            v.rtaoSet = allocateSet(aoPool, rtaoSetLayout);
            v.bevelSet = allocateSet(aoPool, rtaoSetLayout);
            v.shadowSet = allocateSet(aoPool, rtaoSetLayout);
        }
        v.rtaoGeneration = v.bevelGeneration = v.shadowGeneration = 0;
        if (reflectSetLayout)
        {
            for (VkDescriptorSet& set : v.hizSets)
                set = allocateSet(reflectPool, reflectSetLayout);
            for (VkDescriptorSet& set : v.reflectTraceSets)
                set = allocateSet(reflectPool, reflectSetLayout);
            for (VkDescriptorSet& set : v.reflectTemporalSets)
                set = allocateSet(reflectPool, reflectSetLayout);
            for (VkDescriptorSet& set : v.reflectSpatialSets)
                set = allocateSet(reflectPool, reflectSetLayout);
        }
        if (flareSetLayout)
            for (auto& sets : v.flareSets)
                for (VkDescriptorSet& set : sets)
                    set = allocateSet(reflectPool, flareSetLayout);
        if (filmSetLayout)
            for (auto& byDepth : v.filmSets)
                for (auto& sets : byDepth)
                    for (VkDescriptorSet& set : sets)
                        set = allocateSet(reflectPool, filmSetLayout);
        v.reflectTlasGeneration = 0;
        v.reflectEnvEpoch = ~uint64_t(0);
        for (VkDescriptorSet set : {v.aoSampleSet, v.postSet, v.inkSet, v.edlSet})
            writeImage(set, 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, blackBevel.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }

    void destroyViewport(Viewport& v)
    {
        vkDeviceWaitIdle(vk.device);
        for (Frame& f : v.frames)
            releaseCommands(f);
        if (v.pathTrace)
            pathTracer.releaseView(vk, *v.pathTrace);
        v.pathTrace.reset();
        for (Frame& f : v.frames)
        {
            freeStaging(f);
            compute::destroy(vk, f.table);
            compute::destroy(vk, f.instances);
            compute::destroy(vk, f.lights);
            compute::destroy(vk, f.cloudClips);
            compute::destroy(vk, f.pointCells);
            compute::destroy(vk, f.pointOut);
            compute::destroy(vk, f.pointArgs);
            compute::destroy(vk, f.tlasInstances);
            compute::destroy(vk, f.traceTable);
            compute::destroy(vk, f.reflectParams);
            compute::destroy(vk, f.flareParams);
            compute::destroy(vk, f.composeParams);
            compute::destroy(vk, f.ink);
            compute::destroy(vk, f.filmParams);
            compute::destroy(vk, f.atmosphere);
            compute::destroy(vk, f.aerial);
            compute::destroy(vk, f.volumeParams);
            compute::destroy(vk, f.volumeOut);
            f.atmosphereTables.reset();
            if (f.lines)
            {
                vmaUnmapMemory(vk.allocator, f.linesAlloc);
                vmaDestroyBuffer(vk.allocator, f.lines, f.linesAlloc);
            }
            vkDestroySemaphore(vk.device, f.acquired, nullptr);
            if (f.timestamps)
                vkDestroyQueryPool(vk.device, f.timestamps, nullptr);
            vkDestroyFence(vk.device, f.fence, nullptr);
        }
        destroySwapchain(v);
        for (VkDescriptorSet set : {v.gtaoSet, v.denoiseSet, v.aoSampleSet, v.postSet, v.inkSet, v.edlSet, v.taaSets[0][0], v.taaSets[0][1],
                                    v.taaSets[1][0], v.taaSets[1][1], v.volumeSet})
            if (set)
                vkFreeDescriptorSets(vk.device, aoPool, 1, &set);
        for (VkDescriptorSet set : v.composeSets)
            if (set)
                vkFreeDescriptorSets(vk.device, aoPool, 1, &set);
        for (VkDescriptorSet set : v.bloomSets)
            if (set)
                vkFreeDescriptorSets(vk.device, aoPool, 1, &set);
        for (VkDescriptorSet set : v.exposureSets)
            if (set)
                vkFreeDescriptorSets(vk.device, aoPool, 1, &set);
        for (VkDescriptorSet set : {v.rtaoSet, v.bevelSet, v.shadowSet})
            if (set)
                vkFreeDescriptorSets(vk.device, aoPool, 1, &set);
        auto freeReflect = [&](VkDescriptorSet& set) {
            if (set)
                vkFreeDescriptorSets(vk.device, reflectPool, 1, &set);
            set = VK_NULL_HANDLE;
        };
        std::ranges::for_each(v.hizSets, freeReflect);
        std::ranges::for_each(v.reflectTraceSets, freeReflect);
        std::ranges::for_each(v.reflectTemporalSets, freeReflect);
        std::ranges::for_each(v.reflectSpatialSets, freeReflect);
        for (auto& sets : v.flareSets)
            std::ranges::for_each(sets, freeReflect);
        for (auto& byDepth : v.filmSets)
            for (auto& sets : byDepth)
                std::ranges::for_each(sets, freeReflect);
        if (v.swapchain)
            vkDestroySwapchainKHR(vk.device, v.swapchain, nullptr);
        if (v.surface)
            vkDestroySurfaceKHR(vk.instance, v.surface, nullptr);
    }

    /** The most one frame's line and overlay vertices may take; past it the largest sets are cut (fitLineBudget), with a message. */
    static constexpr size_t kMaxLineBytes = size_t(1) << 30;
    /** The last problem reported for the lines buffer, so a problem lasting many frames is logged once. */
    std::string linesProblem;

    void reportLines(std::string problem)
    {
        if (problem == linesProblem)
            return;
        if (!problem.empty())
            log::warn("render: {}", problem);
        else if (!linesProblem.empty())
            log::info("render: lines and overlay draw in full again");
        linesProblem = std::move(problem);
    }

    /** A mapped lines buffer of at least bytes (at most kMaxLineBytes) for f; false, with nothing mapped, when it can't be made. */
    bool ensureLines(Frame& f, size_t bytes)
    {
        if (bytes <= f.linesCapacity && f.linesMapped)
            return true;
        if (f.lines)
        {
            if (f.linesMapped)
                vmaUnmapMemory(vk.allocator, f.linesAlloc);
            vmaDestroyBuffer(vk.allocator, f.lines, f.linesAlloc);
        }
        f.lines = VK_NULL_HANDLE;
        f.linesAlloc = VK_NULL_HANDLE;
        f.linesMapped = nullptr;
        f.linesCapacity = 0;
        const size_t cap = std::clamp<size_t>(bytes + bytes / 2, std::min<size_t>(64 * 1024, kMaxLineBytes), kMaxLineBytes);
        if (bytes > cap)
            return false;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = cap;
        bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        if (VkResult r = vmaCreateBuffer(vk.allocator, &bci, &aci, &f.lines, &f.linesAlloc, nullptr); r != VK_SUCCESS)
        {
            f.lines = VK_NULL_HANDLE;
            f.linesAlloc = VK_NULL_HANDLE;
            reportLines(std::format("no {} MB buffer for lines and overlay ({}); they are not drawn", cap >> 20, vkResultName(r)));
            return false;
        }
        if (VkResult r = vmaMapMemory(vk.allocator, f.linesAlloc, &f.linesMapped); r != VK_SUCCESS || !f.linesMapped)
        {
            vmaDestroyBuffer(vk.allocator, f.lines, f.linesAlloc);
            f.lines = VK_NULL_HANDLE;
            f.linesAlloc = VK_NULL_HANDLE;
            f.linesMapped = nullptr;
            reportLines(std::format("the {} MB lines and overlay buffer could not be mapped ({}); they are not drawn", cap >> 20, vkResultName(r)));
            return false;
        }
        f.linesCapacity = cap;
        return true;
    }

    void initDescriptors()
    {
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.bindingCount = 1;
        lci.pBindings = &b;
        vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &atlasSetLayout);

        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4}};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pci.maxSets = 16;
        pci.poolSizeCount = 2;
        pci.pPoolSizes = sizes;
        vkCreateDescriptorPool(vk.device, &pci, nullptr, &descriptorPool);

        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = descriptorPool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &atlasSetLayout;
        vkAllocateDescriptorSets(vk.device, &ai, &atlasSet);

        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(vk.device, &sci, nullptr, &linearSampler);

        // A 1x1 white atlas so the set is always valid before real text arrives.
        auto blank = std::make_shared<OverlayAtlas>();
        blank->width = blank->height = 1;
        blank->pixels = {255};
        uploadAtlas(blank);
        initEnvironment();
        initMaterials();
        initAo();
    }

    void destroyDescriptors()
    {
        destroyAo();
        destroyMaterials();
        destroyEnvironment();
        destroyImage(atlasImage);
        if (linearSampler)
            vkDestroySampler(vk.device, linearSampler, nullptr);
        if (descriptorPool)
            vkDestroyDescriptorPool(vk.device, descriptorPool, nullptr);
        if (atlasSetLayout)
            vkDestroyDescriptorSetLayout(vk.device, atlasSetLayout, nullptr);
        linearSampler = VK_NULL_HANDLE;
        descriptorPool = VK_NULL_HANDLE;
        atlasSetLayout = VK_NULL_HANDLE;
    }

    /** Sampled image with a full mip chain and optional cube layers, ready to be filled by uploadImage. */
    Image createTexture(VkFormat format, VkExtent2D extent, uint32_t mips, bool cube, VkImageUsageFlags extraUsage = 0,
                        VkComponentMapping swizzle = {})
    {
        Image img;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = format;
        ici.extent = {extent.width, extent.height, 1};
        ici.mipLevels = mips;
        ici.arrayLayers = cube ? 6 : 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | extraUsage;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        vmaCreateImage(vk.allocator, &ici, &aci, &img.image, &img.alloc, nullptr);

        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = img.image;
        vci.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.components = swizzle;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, ici.arrayLayers};
        vkCreateImageView(vk.device, &vci, nullptr, &img.view);
        return img;
    }

    /**
     * Copies tightly packed texels into every mip and layer of an image and leaves it shader-readable. Waits for
     * the queue, so only for rare uploads, and only when no in-flight frame can still be reading the image.
     */
    void uploadImage(VkImage image, VkExtent2D extent, uint32_t mips, uint32_t layers, size_t texelBytes,
                     const std::vector<const void*>& mipData)
    {
        LILA_ZONE();

        std::vector<VkBufferImageCopy> regions;
        size_t total = 0;
        for (uint32_t mip = 0; mip < mips; ++mip)
        {
            uint32_t w = std::max(extent.width >> mip, 1u), h = std::max(extent.height >> mip, 1u);
            VkBufferImageCopy region{};
            region.bufferOffset = total;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, layers};
            region.imageExtent = {w, h, 1};
            regions.push_back(region);
            total += size_t(w) * h * layers * texelBytes;
        }

        VkBuffer staging;
        VmaAllocation stagingAlloc;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = total;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        vmaCreateBuffer(vk.allocator, &bci, &aci, &staging, &stagingAlloc, nullptr);
        void* mapped;
        vmaMapMemory(vk.allocator, stagingAlloc, &mapped);
        for (uint32_t mip = 0; mip < mips; ++mip)
        {
            size_t end = mip + 1 < mips ? size_t(regions[mip + 1].bufferOffset) : total;
            std::memcpy(static_cast<char*>(mapped) + regions[mip].bufferOffset, mipData[mip], end - size_t(regions[mip].bufferOffset));
        }
        vmaUnmapMemory(vk.allocator, stagingAlloc);
        vmaFlushAllocation(vk.allocator, stagingAlloc, 0, VK_WHOLE_SIZE);

        VkCommandPool pool;
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = vk.queueFamily;
        vkCreateCommandPool(vk.device, &pci, nullptr, &pool);
        VkCommandBuffer cmd;
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        vkAllocateCommandBuffers(vk.device, &cai, &cmd);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        cullCmd = VK_NULL_HANDLE;
        barrier(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, mips, layers);
        vkCmdCopyBufferToImage(cmd, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()), regions.data());
        barrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, mips, layers);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vkQueueSubmit(vk.queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(vk.queue);
        vkDestroyCommandPool(vk.device, pool, nullptr);
        vmaDestroyBuffer(vk.allocator, staging, stagingAlloc);
    }

    /** Rare (font changes), so it just waits for the queue. */
    void uploadAtlas(std::shared_ptr<const OverlayAtlas> atlas)
    {
        LILA_ZONE();

        vkDeviceWaitIdle(vk.device);
        destroyImage(atlasImage);
        VkExtent2D extent{uint32_t(atlas->width), uint32_t(atlas->height)};
        atlasImage = createTexture(VK_FORMAT_R8_UNORM, extent, 1, false);
        uploadImage(atlasImage.image, extent, 1, 1, 1, {atlas->pixels.data()});

        VkDescriptorImageInfo ii{linearSampler, atlasImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = atlasSet;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &ii;
        vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
        uploadedAtlas = atlas.get();
        atlasKeepAlive = std::move(atlas);
    }

    // ---------------------------------------------------------------- environment

    void initEnvironment()
    {
        LILA_ZONE();

        VkDescriptorSetLayoutBinding b[4] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        };
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.bindingCount = 4;
        lci.pBindings = b;
        vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &envSetLayout);
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = descriptorPool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &envSetLayout;
        vkAllocateDescriptorSets(vk.device, &ai, &envSet);

        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = VK_LOD_CLAMP_NONE;
        vkCreateSampler(vk.device, &sci, nullptr, &envSampler);

        VkSamplerCreateInfo ssci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        ssci.magFilter = ssci.minFilter = VK_FILTER_NEAREST;
        ssci.addressModeU = ssci.addressModeV = ssci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(vk.device, &ssci, nullptr, &shadowSampler);
        shadowAtlas = createImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, {kShadowAtlas, kShadowAtlas},
                                  VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
        {
            VkDescriptorImageInfo ii{shadowSampler, shadowAtlas.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = envSet;
            w.dstBinding = 3;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &ii;
            vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
        }

        std::vector<uint16_t> lut = buildBrdfLut(kBrdfLutSize);
        VkExtent2D lutExtent{uint32_t(kBrdfLutSize), uint32_t(kBrdfLutSize)};
        brdfLut = createTexture(VK_FORMAT_R16G16_SFLOAT, lutExtent, 1, false);
        uploadImage(brdfLut.image, lutExtent, 1, 1, 4, {lut.data()});

        EnvironmentData placeholder;
        placeholder.size = 1;
        placeholder.mips = {std::vector<uint16_t>(6 * 4, 0)};
        uploadEnvironment(placeholder);
        envLoaded = false;
    }

    /** Swaps in a new environment. Waits for the GPU so no in-flight frame still samples the old one. */
    void uploadEnvironment(const EnvironmentData& env)
    {
        LILA_ZONE();

        ++uploadEpoch;
        vkDeviceWaitIdle(vk.device);
        destroyImage(envCube);
        destroyBuffer(envUniforms);
        uint32_t mips = uint32_t(env.mips.size());
        VkExtent2D extent{uint32_t(env.size), uint32_t(env.size)};
        envCube = createTexture(VK_FORMAT_R16G16B16A16_SFLOAT, extent, mips, true);
        std::vector<const void*> data;
        for (const auto& mip : env.mips)
            data.push_back(mip.data());
        uploadImage(envCube.image, extent, mips, 6, 8, data);
        envUniforms = createBuffer(env.sh.data(), sizeof(env.sh), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        envMaxLod = float(mips - 1);
        envAmbient = glm::vec3(env.sh[0]) * 0.282095f;
        envLoaded = true;
        pathTracer.setEnvironment(vk, env);

        VkDescriptorImageInfo cube{envSampler, envCube.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo lut{linearSampler, brdfLut.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo ubo{envUniforms.buffer, 0, sizeof(env.sh)};
        VkWriteDescriptorSet w[3]{};
        for (uint32_t i = 0; i < 3; ++i)
        {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = envSet;
            w[i].dstBinding = i;
            w[i].descriptorCount = 1;
            w[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        }
        w[0].pImageInfo = &cube;
        w[1].pImageInfo = &lut;
        w[2].pBufferInfo = &ubo;
        vkUpdateDescriptorSets(vk.device, 3, w, 0, nullptr);
    }

    void destroyEnvironment()
    {
        destroyImage(envCube);
        destroyImage(brdfLut);
        destroyImage(shadowAtlas);
        if (shadowSampler)
            vkDestroySampler(vk.device, shadowSampler, nullptr);
        shadowSampler = VK_NULL_HANDLE;
        destroyBuffer(envUniforms);
        if (envSampler)
            vkDestroySampler(vk.device, envSampler, nullptr);
        if (envSetLayout)
            vkDestroyDescriptorSetLayout(vk.device, envSetLayout, nullptr);
        envSampler = VK_NULL_HANDLE;
        envSetLayout = VK_NULL_HANDLE;
    }

    /** Starts building the environment for path on a worker. Call with mutex held and no build running. */
    void startEnvironmentBuild(const std::string& path)
    {
        if (envWorker.joinable())
            envWorker.join();
        envBusy = true;
        envRequested = path;
        envWorker = std::thread([this, path] {
            LILA_THREAD_NAME("Environment");
            auto t0 = std::chrono::steady_clock::now();
            auto env = std::make_unique<EnvironmentData>();
            HdrImage hdr;
            std::string error;
            glm::dvec3 skyEye(0.0);
            if (path.empty())
                *env = buildStudioEnvironment();
            else if (const std::optional<AtmosphereFrame> sky = parseAtmosphereKey(path, &skyEye))
                *env = buildAtmosphereEnvironment(*sky, skyEye);
            else if (loadHdr(std::filesystem::path(reinterpret_cast<const char8_t*>(path.c_str())), hdr, error))
                *env = buildEnvironment(hdr);
            else
            {
                log::error("render: cannot load environment {}: {}", path, error);
                *env = buildStudioEnvironment();
            }
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            log::info("render: environment '{}' built in {} ms", path.empty() ? "studio" : isAtmosphereKey(path) ? "sky atmosphere" : path, ms);
            {
                std::shared_ptr<const EnvProbe> built = makeEnvProbe(*env);
                std::scoped_lock probeLock(probeMutex);
                probe = std::move(built);
                probePath = path;
            }

            std::scoped_lock lock(mutex);
            envReady = std::move(env);
            envBusy = false;
            for (auto& [id, v] : viewports)
                v->pending = true;
            cv.notify_all();
        });
    }

    /** With mutex held: starts a build when the wanted environment changed and hands over a finished one. */
    std::unique_ptr<EnvironmentData> pollEnvironment(const std::string& wanted)
    {
        if (!envBusy && !envReady && wanted != envRequested)
            startEnvironmentBuild(wanted);
        return std::move(envReady);
    }

    /** Host-visible buffer; on ReBAR GPUs VMA puts it in device memory, so no staging copy is needed. */
    AllocatedBuffer createBuffer(const void* data, size_t size, VkBufferUsageFlags usage)
    {
        AllocatedBuffer b;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = std::max<size_t>(size, 16);
        bci.usage = usage;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        vmaCreateBuffer(vk.allocator, &bci, &aci, &b.buffer, &b.alloc, &info);
        constexpr size_t kBlock = size_t(4) << 20;
        if (size > kBlock)
            tbb::parallel_for(size_t(0), (size + kBlock - 1) / kBlock, [&](size_t k) {
                std::memcpy(static_cast<char*>(info.pMappedData) + k * kBlock, static_cast<const char*>(data) + k * kBlock,
                            std::min(kBlock, size - k * kBlock));
            });
        else if (size)
            std::memcpy(info.pMappedData, data, size);
        vmaFlushAllocation(vk.allocator, b.alloc, 0, VK_WHOLE_SIZE);
        return b;
    }

    /**
     * A device-local copy of data, filled by a copy recorded into cmd. The staging buffer is freed once the frame's fence
     * signals. Falls back to host memory when device memory is full.
     */
    AllocatedBuffer deviceBuffer(VkCommandBuffer cmd, Frame& f, const void* data, size_t size, VkBufferUsageFlags usage)
    {
        AllocatedBuffer b;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = std::max<size_t>(size, 16);
        bci.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateBuffer(vk.allocator, &bci, &aci, &b.buffer, &b.alloc, nullptr) != VK_SUCCESS)
            return createBuffer(data, size, usage);
        if (size)
        {
            AllocatedBuffer staging = createBuffer(data, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            f.staging.push_back(staging);
            const VkBufferCopy region{0, 0, size};
            vkCmdCopyBuffer(cmd, staging.buffer, b.buffer, 1, &region);
        }
        return b;
    }

    void destroyStrands(GpuStrands& g)
    {
        for (AllocatedBuffer* b : {&g.segments, &g.strands, &g.points, &g.header})
            destroyBuffer(*b);
    }

    void destroyBuffer(AllocatedBuffer& b)
    {
        if (b.buffer)
            vmaDestroyBuffer(vk.allocator, b.buffer, b.alloc);
        b = {};
    }

    /**
     * The mesh's GPU copy, made on first use. With cmd and f the copy goes to device memory through a copy recorded into
     * cmd; without them it reads from host memory, which is slow for dense meshes once the BAR heap is full.
     */
    GpuMesh* gpuMesh(const std::shared_ptr<const RenderMesh>& mesh, VkCommandBuffer cmd = VK_NULL_HANDLE, Frame* f = nullptr)
    {
        auto upload = [&](const void* data, size_t size, VkBufferUsageFlags usage) {
            return f ? deviceBuffer(cmd, *f, data, size, usage) : createBuffer(data, size, usage);
        };
        // Static meshes can be traced: their buffers feed acceleration structure builds.
        const VkBufferUsageFlags traceable = vk.rayQuery ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                                               VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR
                                                         : 0;
        // Looked up first: inserting this entry may rehash the cache under the base's.
        AllocatedBuffer shared;
        if (mesh->shareVertices)
            shared = gpuMesh(mesh->shareVertices, cmd, f)->vertices;
        auto it = meshCache.find(mesh->key);
        if (it == meshCache.end())
        {
            LILA_ZONE_N("gpuMesh upload");
            GpuMesh g;
            if (mesh->shareVertices)
            {
                g.vertices = shared;
                g.sharedVertices = true;
            }
            else if (mesh->dynamic)
            {
                DynamicVertices& dv = *mesh->dynamic;
                std::scoped_lock lock(dv.mutex);
                g.vertices = upload(dv.vertices.data(), dv.vertices.size() * sizeof(MeshVertex),
                                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
                dv.dirty.clear();
                dv.allDirty = false;
            }
            else
            {
                // A displaced mesh's vertices are rewritten by the displacement kernel.
                const VkBufferUsageFlags displaced = mesh->displaceDirs.empty() ? 0
                                                         : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                g.vertices = upload(mesh->vertices.data(), mesh->vertices.size() * sizeof(MeshVertex),
                                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | traceable | displaced);
            }
            g.indices = upload(mesh->indices.data(), mesh->indices.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT | traceable);
            g.edges = upload(mesh->edgePoints.data(), mesh->edgePoints.size() * sizeof(glm::vec3),
                             VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | (mesh->dynamic ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : 0));
            g.indexCount = uint32_t(mesh->indices.size());
            g.edgePointCount = uint32_t(mesh->edgePoints.size());
            if (!mesh->edgeMask.empty() && meshWirePipeline)
                g.edgeMask = maskBuffer(cmd, f, mesh->edgeMask);
            if (!mesh->grunge.empty())
                g.grunge = maskBuffer(cmd, f, mesh->grunge);
            if (!mesh->edgeIndices.empty())
            {
                g.edgeIndices = upload(mesh->edgeIndices.data(), mesh->edgeIndices.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
                g.edgeIndexCount = uint32_t(mesh->edgeIndices.size());
            }
            g.keep = mesh;
            it = meshCache.emplace(mesh->key, std::move(g)).first;
            ++uploadEpoch;
            ++meshUploads;
        }
        else if (mesh->shareVertices)
            it->second.vertices = shared;
        it->second.lastUsed = frameCounter;
        return &it->second;
    }

    /** A storage buffer with a device address holding words, copied through a staging buffer when cmd and f are given. */
    compute::Buffer maskBuffer(VkCommandBuffer cmd, Frame* f, const std::vector<uint32_t>& words)
    {
        const size_t bytes = words.size() * sizeof(uint32_t);
        try
        {
            if (!f)
                return compute::hostBuffer(vk, words.data(), bytes);
            compute::Buffer b = compute::makeBuffer(vk, bytes, 0, compute::Host::None);
            AllocatedBuffer staging = createBuffer(words.data(), bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            f->staging.push_back(staging);
            const VkBufferCopy region{0, 0, bytes};
            vkCmdCopyBuffer(cmd, staging.buffer, b.buffer, 1, &region);
            return b;
        }
        catch (const std::exception& e)
        {
            log::warn("render: {}; the wire draws as lines", e.what());
            return {};
        }
    }

    /** Logs the first failed submit or present; after a lost device nothing draws again until Lila restarts. */
    void checkQueue(VkResult r, const char* what)
    {
        if (r == VK_ERROR_DEVICE_LOST)
            deviceLost = true;
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR || std::exchange(queueFailed, true))
            return;
        log::error("render: {} failed ({}); the viewport stops drawing until Lila restarts", what, vkResultName(r));
    }
    bool queueFailed = false;
    std::atomic<bool> deviceLost = false;

    /**
     * Drops GPU copies no frame has drawn for a while, and at once those nothing else holds any more: views draw on
     * demand, so an idle viewport would otherwise keep a replaced dense mesh in memory indefinitely.
     */
    void evictMeshes()
    {
        const bool sweep = frameCounter % 120 == 0;
        std::vector<uint64_t> stale;
        for (auto& [key, g] : meshCache)
            if ((sweep && g.lastUsed + 240 < frameCounter) || (g.keep.use_count() == 1 && g.lastUsed != frameCounter))
                stale.push_back(key);
        if (stale.empty())
            return;
        vkDeviceWaitIdle(vk.device);
        for (uint64_t key : stale)
        {
            GpuMesh& g = meshCache[key];
            destroyBlas(g);
            if (!g.sharedVertices)
                destroyBuffer(g.vertices);
            destroyBuffer(g.indices);
            destroyBuffer(g.edges);
            destroyBuffer(g.edgeIndices);
            compute::destroy(vk, g.edgeMask);
            compute::destroy(vk, g.grunge);
            dropDisplacement(key);
            meshCache.erase(key);
            ++meshEvictions;
        }
    }

    /** Drops component dots no frame has drawn for a while: each selection change makes a new cloud. */
    /** Point cloud chunks no frame drew for a while, then the least recently drawn while the cache is over budget. */
    void evictChunks()
    {
        std::vector<std::pair<uint64_t, uint64_t>> byAge;
        for (auto& [key, g] : chunkCache)
            if (g.lastUsed + (g.transient ? 8 : 240) < frameCounter || chunkBytes > kCloudBytes)
                byAge.emplace_back(g.lastUsed, key);
        if (byAge.empty())
            return;
        std::ranges::sort(byAge);
        vkDeviceWaitIdle(vk.device);
        for (const auto& [used, key] : byAge)
        {
            const bool stale = used + (chunkCache[key].transient ? 8 : 240) < frameCounter;
            // Never what the last frames drew; past the budget, oldest first until a tenth is free again.
            if (used + 2 >= frameCounter || (!stale && chunkBytes <= kCloudBytes * 9 / 10))
                continue;
            GpuChunk& g = chunkCache[key];
            chunkBytes -= g.bytes;
            destroyBuffer(g.buffer);
            chunkCache.erase(key);
        }
    }

    void evictPoints()
    {
        if (frameCounter % 30 == 15)
            evictChunks();
        if (frameCounter % 30 != 0)
            return;
        std::vector<uint64_t> stale;
        for (auto& [key, g] : pointCache)
            if (g.lastUsed + 8 < frameCounter)
                stale.push_back(key);
        std::vector<uint64_t> staleStrands;
        for (auto& [key, g] : strandCache)
            if (g.lastUsed + 8 < frameCounter)
                staleStrands.push_back(key);
        if (stale.empty() && staleStrands.empty())
            return;
        vkDeviceWaitIdle(vk.device);
        for (uint64_t key : stale)
        {
            destroyBuffer(pointCache[key].buffer);
            pointCache.erase(key);
        }
        for (uint64_t key : staleStrands)
        {
            destroyStrands(strandCache[key]);
            strandCache.erase(key);
        }
    }

    void destroyMeshes()
    {
        for (auto& [key, g] : pointCache)
            destroyBuffer(g.buffer);
        pointCache.clear();
        for (auto& [key, g] : chunkCache)
            destroyBuffer(g.buffer);
        chunkCache.clear();
        chunkBytes = 0;
        for (auto& [key, g] : strandCache)
            destroyStrands(g);
        strandCache.clear();
        heightfields.destroy(vk);
        for (auto& [key, g] : meshCache)
        {
            destroyBlas(g);
            if (!g.sharedVertices)
                destroyBuffer(g.vertices);
            destroyBuffer(g.indices);
            destroyBuffer(g.edges);
            destroyBuffer(g.edgeIndices);
            compute::destroy(vk, g.edgeMask);
            compute::destroy(vk, g.grunge);
            dropDisplacement(key);
        }
        meshCache.clear();
        for (auto& [key, h] : heightTexels)
            compute::destroy(vk, h.texels);
        heightTexels.clear();
        displaceKernel.destroy(vk);
        pathTracer.destroy(vk);
        if (tlas)
            vkDestroyAccelerationStructureKHR(vk.device, tlas, nullptr);
        tlas = VK_NULL_HANDLE;
        compute::destroy(vk, tlasBuffer);
        compute::destroy(vk, tlasScratch);
        tlasCapacity = 0;
    }

    // ---------------------------------------------------------------- materials

    void initMaterials()
    {
        LILA_ZONE();

        VkDescriptorSetLayoutBinding b[kMaterialBindings];
        for (uint32_t i = 0; i < kMaterialBindings; ++i)
            b[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.bindingCount = kMaterialBindings;
        lci.pBindings = b;
        vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &materialSetLayout);

        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxMaterialSets * kMaterialBindings};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pci.maxSets = kMaxMaterialSets;
        pci.poolSizeCount = 1;
        pci.pPoolSizes = &size;
        vkCreateDescriptorPool(vk.device, &pci, nullptr, &materialPool);

        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sci.maxLod = VK_LOD_CLAMP_NONE;
        sci.anisotropyEnable = vk.anisotropy;
        sci.maxAnisotropy = vk.anisotropy ? std::min(8.0f, vk.properties.limits.maxSamplerAnisotropy) : 1.0f;
        vkCreateSampler(vk.device, &sci, nullptr, &materialSampler);
        initBindless();

        auto placeholder = [&](uint64_t key, VkFormat format, std::array<uint8_t, 4> texel) {
            GpuTexture& t = textures[key];
            t.image = createTexture(format, {1, 1}, 1, false);
            t.view = t.image.view;
            uploadImage(t.image.image, {1, 1}, 1, 1, 4, {texel.data()});
            assignSlot(t);
        };
        placeholder(kWhiteSrgbKey, VK_FORMAT_R8G8B8A8_SRGB, {255, 255, 255, 255});
        placeholder(kWhiteLinearKey, VK_FORMAT_R8G8B8A8_UNORM, {255, 255, 255, 255});
        placeholder(kFlatNormalKey, VK_FORMAT_R8G8B8A8_UNORM, {128, 128, 255, 255});
    }

    /** Whether images of a format can have their mips blitted (and be filtered). */
    bool canBlit(VkFormat f)
    {
        auto it = blittable.find(f);
        if (it != blittable.end())
            return it->second;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(vk.physical, f, &fp);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        return blittable[f] = (fp.optimalTilingFeatures & need) == need;
    }

    /** The bindless array, when the device has descriptor indexing and the bindless mesh shader is there. */
    void initBindless()
    {
        if (!vk.descriptorIndexing || loadSpirv("mesh_bindless.spv").empty())
            return;
        LILA_ZONE();

        VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p12};
        vkGetPhysicalDeviceProperties2(vk.physical, &p2);
        // The rest of the mesh layout (environment and AO sets) counts against the same per-stage limits.
        uint32_t limit = std::min({p12.maxDescriptorSetUpdateAfterBindSampledImages, p12.maxDescriptorSetUpdateAfterBindSamplers,
                                   p12.maxPerStageDescriptorUpdateAfterBindSampledImages, p12.maxPerStageDescriptorUpdateAfterBindSamplers,
                                   p12.maxPerStageUpdateAfterBindResources});
        bindlessCapacity = std::min(kMaxBindless, limit > 16 ? limit - 16 : 0);
        if (bindlessCapacity < 64)
            return;

        VkDescriptorBindingFlags flags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                         VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo bfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        bfi.bindingCount = 1;
        bfi.pBindingFlags = &flags;
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, bindlessCapacity,
                                       VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.pNext = &bfi;
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        lci.bindingCount = 1;
        lci.pBindings = &b;
        if (vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &bindlessLayout) != VK_SUCCESS)
            return;

        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, bindlessCapacity};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        pci.maxSets = 1;
        pci.poolSizeCount = 1;
        pci.pPoolSizes = &size;
        if (vkCreateDescriptorPool(vk.device, &pci, nullptr, &bindlessPool) != VK_SUCCESS)
        {
            destroyBindless();
            return;
        }
        VkDescriptorSetVariableDescriptorCountAllocateInfo vci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO};
        vci.descriptorSetCount = 1;
        vci.pDescriptorCounts = &bindlessCapacity;
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.pNext = &vci;
        ai.descriptorPool = bindlessPool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &bindlessLayout;
        if (vkAllocateDescriptorSets(vk.device, &ai, &bindlessSet) != VK_SUCCESS)
        {
            destroyBindless();
            return;
        }
        bindless = true;
        log::info("render: bindless materials ({} textures)", bindlessCapacity);
    }

    void destroyBindless()
    {
        if (bindlessPool)
            vkDestroyDescriptorPool(vk.device, bindlessPool, nullptr);
        if (bindlessLayout)
            vkDestroyDescriptorSetLayout(vk.device, bindlessLayout, nullptr);
        bindlessPool = VK_NULL_HANDLE;
        bindlessLayout = VK_NULL_HANDLE;
        bindlessSet = VK_NULL_HANDLE;
        bindless = false;
        freeSlots.clear();
        nextSlot = 0;
    }

    /** Gives a texture a bindless slot pointing at its view. Without one it samples as its placeholder. */
    void assignSlot(GpuTexture& t)
    {
        if (!bindless || t.slot != kNoSlot || !t.view)
            return;
        if (!freeSlots.empty())
        {
            t.slot = freeSlots.back();
            freeSlots.pop_back();
        }
        else if (nextSlot < bindlessCapacity)
            t.slot = nextSlot++;
        else
        {
            if (!warnedSlots)
                log::warn("render: more than {} material textures, so the rest draw blank", bindlessCapacity);
            warnedSlots = true;
            return;
        }
        VkDescriptorImageInfo info{materialSampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = bindlessSet;
        w.dstBinding = 0;
        w.dstArrayElement = t.slot;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &info;
        vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
    }

    void destroyMaterials()
    {
        streamLoader.reset();
        streamed.clear();
        for (auto& [key, t] : textures)
            destroyImage(t.image);
        textures.clear();
        materialSets.clear();
        destroyBindless();
        if (materialSampler)
            vkDestroySampler(vk.device, materialSampler, nullptr);
        if (materialPool)
            vkDestroyDescriptorPool(vk.device, materialPool, nullptr);
        if (materialSetLayout)
            vkDestroyDescriptorSetLayout(vk.device, materialSetLayout, nullptr);
        materialSampler = VK_NULL_HANDLE;
        materialPool = VK_NULL_HANDLE;
        materialSetLayout = VK_NULL_HANDLE;
    }

    static void mipBarrier(VkCommandBuffer cmd, VkImage image, uint32_t baseMip, uint32_t mips, VkImageLayout from, VkImageLayout to,
                           VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess)
    {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = srcStage;
        b.srcAccessMask = srcAccess;
        b.dstStageMask = dstStage;
        b.dstAccessMask = dstAccess;
        b.oldLayout = from;
        b.newLayout = to;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, baseMip, mips, 0, 1};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
    }

    /**
     * Records the upload of a texture and its mip chain into cmd, ahead of the frame's rendering. The staging buffer
     * lives until the frame's fence signals. False for malformed images, which then draw as if absent.
     */
    bool uploadTexture(VkCommandBuffer cmd, Frame& f, const TextureImage& t)
    {
        LILA_ZONE();

        if (t.blocks)
            return uploadBlocks(cmd, f, t);
        const size_t bytes = size_t(t.width) * size_t(t.height) * size_t(texelBytes(t.format));
        if (t.width <= 0 || t.height <= 0 || t.rgba.size() < bytes)
            return false;
        ++uploadEpoch;
        VkFormat format = vkFormat(t.format, t.srgb);
        VkExtent2D extent{uint32_t(t.width), uint32_t(t.height)};
        uint32_t mips = 1;
        if (canBlit(format))
            while ((std::max(extent.width, extent.height) >> mips) > 0)
                ++mips;

        GpuTexture g;
        g.image = createTexture(format, extent, mips, false, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, sampleSwizzle(t.format));
        g.view = g.image.view;
        g.lastUsed = frameCounter;
        AllocatedBuffer staging = createBuffer(t.rgba.data(), bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        f.staging.push_back(staging);

        constexpr auto transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        mipBarrier(cmd, g.image.image, 0, mips, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                   transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {extent.width, extent.height, 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, g.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        for (uint32_t mip = 1; mip < mips; ++mip)
        {
            mipBarrier(cmd, g.image.image, mip - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, transfer,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT, transfer, VK_ACCESS_2_TRANSFER_READ_BIT);
            int32_t sw = int32_t(std::max(extent.width >> (mip - 1), 1u)), sh = int32_t(std::max(extent.height >> (mip - 1), 1u));
            int32_t dw = int32_t(std::max(extent.width >> mip, 1u)), dh = int32_t(std::max(extent.height >> mip, 1u));
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip - 1, 0, 1};
            blit.srcOffsets[1] = {sw, sh, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1};
            blit.dstOffsets[1] = {dw, dh, 1};
            vkCmdBlitImage(cmd, g.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                           VK_FILTER_LINEAR);
        }
        constexpr auto sampled = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        if (mips > 1)
            mipBarrier(cmd, g.image.image, 0, mips - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, transfer,
                       VK_ACCESS_2_TRANSFER_READ_BIT, sampled, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        mipBarrier(cmd, g.image.image, mips - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, transfer,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT, sampled, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        assignSlot(g);
        textures[t.key] = g;
        return true;
    }

    /** A BC5 normal map (or UDIM set of them), whose blue the shader rebuilds. */
    static bool isTwoChannelNormal(const TexturePtr& t)
    {
        if (t && t->isUdimSet())
            return t->tiles.front().image && isTwoChannelNormal(t->tiles.front().image);
        return t && (t->blocks == dds::Format::BC5 || (t->stream && t->stream->format == dds::Format::BC5));
    }

    static VkFormat blockFormat(dds::Format f, bool srgb)
    {
        switch (f)
        {
        case dds::Format::BC1: return srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case dds::Format::BC2: return srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
        case dds::Format::BC3: return srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
        case dds::Format::BC4: return VK_FORMAT_BC4_UNORM_BLOCK;
        case dds::Format::BC5: return VK_FORMAT_BC5_UNORM_BLOCK;
        case dds::Format::BC7: return srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
        default: return VK_FORMAT_UNDEFINED;
        }
    }

    bool canSampleBlocks(VkFormat f)
    {
        if (!vk.bcTextures || f == VK_FORMAT_UNDEFINED)
            return false;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(vk.physical, f, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        return (fp.optimalTilingFeatures & need) == need;
    }

    /**
     * A block-compressed texture: its levels copied as they are, no mips generated. Devices without BC sampling get
     * the largest level decoded to RGBA8 instead, through the plain path.
     */
    bool uploadBlocks(VkCommandBuffer cmd, Frame& f, const TextureImage& t)
    {
        const dds::Format bf = *t.blocks;
        const VkFormat format = blockFormat(bf, t.srgb);
        size_t total = 0;
        for (int l = 0, w = t.width, h = t.height; l < t.mipLevels; ++l, w = std::max(1, w / 2), h = std::max(1, h / 2))
            total += dds::levelBytes(bf, w, h);
        if (t.width <= 0 || t.height <= 0 || t.mipLevels < 1 || t.rgba.size() < total)
            return false;
        if (!canSampleBlocks(format))
        {
            TextureImage plain;
            plain.width = t.width;
            plain.height = t.height;
            plain.srgb = t.srgb && bf != dds::Format::BC4 && bf != dds::Format::BC5;
            plain.rgba = dds::decodeRgba8(bf, t.width, t.height, t.rgba.data());
            plain.key = t.key;
            return uploadTexture(cmd, f, plain);
        }
        ++uploadEpoch;
        constexpr auto R = VK_COMPONENT_SWIZZLE_R, G = VK_COMPONENT_SWIZZLE_G, zero = VK_COMPONENT_SWIZZLE_ZERO,
                       one = VK_COMPONENT_SWIZZLE_ONE;
        // A BC5 normal map leaves blue empty; the shader rebuilds it (MatNormalXY).
        const VkComponentMapping swizzle = bf == dds::Format::BC4 ? VkComponentMapping{R, R, R, one}
                                           : bf == dds::Format::BC5 ? VkComponentMapping{R, G, zero, one}
                                                                    : VkComponentMapping{};
        const uint32_t mips = uint32_t(t.mipLevels);
        GpuTexture g;
        g.image = createTexture(format, VkExtent2D{uint32_t(t.width), uint32_t(t.height)}, mips, false, 0, swizzle);
        g.view = g.image.view;
        g.lastUsed = frameCounter;
        AllocatedBuffer staging = createBuffer(t.rgba.data(), total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        f.staging.push_back(staging);

        constexpr auto transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        mipBarrier(cmd, g.image.image, 0, mips, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                   transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        std::vector<VkBufferImageCopy> regions;
        size_t offset = 0;
        for (uint32_t l = 0; l < mips; ++l)
        {
            const uint32_t w = std::max(uint32_t(t.width) >> l, 1u), h = std::max(uint32_t(t.height) >> l, 1u);
            VkBufferImageCopy r{};
            r.bufferOffset = offset;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
            r.imageExtent = {w, h, 1};
            regions.push_back(r);
            offset += dds::levelBytes(bf, int(w), int(h));
        }
        vkCmdCopyBufferToImage(cmd, staging.buffer, g.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()), regions.data());
        mipBarrier(cmd, g.image.image, 0, mips, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, transfer,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        assignSlot(g);
        textures[t.key] = g;
        return true;
    }

    /** Records a GPU image's queued updates and registers it as a texture on first use. False when it has no device image. */
    bool prepareGpuImage(VkCommandBuffer cmd, Frame& f, const TexturePtr& t)
    {
        std::vector<compute::Buffer> staging;
        const bool ok = t->gpu->prepare(vk, cmd, staging);
        for (const compute::Buffer& b : staging)
            f.staging.push_back({b.buffer, b.alloc});
        if (!ok)
            return false;
        auto [it, added] = textures.try_emplace(t->key);
        if (added)
        {
            it->second.view = t->gpu->view();
            it->second.keep = t;
            it->second.lastUsed = frameCounter;
            assignSlot(it->second);
        }
        return true;
    }

    /**
     * Key of an uploaded texture, or the placeholder's when the map is missing or failed to upload. A UDIM set gives its
     * first uploaded tile (what the fixed sampler path shows) and keeps all its tiles alive.
     */
    uint64_t textureKey(const TexturePtr& t, uint64_t placeholder)
    {
        if (!t)
            return placeholder;
        if (t->vt)
            return bindless ? t->key : placeholder;
        if (t->isUdimSet())
        {
            // Without the bindless array the whole set draws through its atlas.
            if (!bindless && t->atlas)
                return textureKey(t->atlas, placeholder);
            uint64_t first = placeholder;
            for (const UdimTile& tile : t->tiles)
                if (tile.image && !tile.image->isUdimSet())
                    if (uint64_t k = textureKey(tile.image, placeholder); k != placeholder && first == placeholder)
                        first = k;
            return first;
        }
        auto it = textures.find(t->key);
        if (it == textures.end())
            return placeholder;
        it->second.lastUsed = frameCounter;
        return t->key;
    }

    /** Uploads a map (every tile of a UDIM set) the first time a frame uses it, and lands a GPU image's updates. */
    void prepareTexture(VkCommandBuffer cmd, Frame& f, const TexturePtr& t, const char* what)
    {
        if (!t)
            return;
        if (t->isUdimSet())
        {
            if (!bindless && t->atlas)
            {
                prepareTexture(cmd, f, t->atlas, what);
                return;
            }
            for (const UdimTile& tile : t->tiles)
                if (tile.image && !tile.image->isUdimSet())
                    prepareTexture(cmd, f, tile.image, what);
            return;
        }
        if (t->vt)
        {
            for (const TexturePtr& chunk : vt::chunkTextures(*t))
                prepareGpuImage(cmd, f, chunk);
            frameUsesVt = true;
        }
        else if (t->gpu)
            prepareGpuImage(cmd, f, t);
        else if (t->stream)
            prepareStreamed(cmd, f, t);
        else if (!textures.contains(t->key) && !uploadTexture(cmd, f, *t))
            log::warn("render: skipped a malformed {}x{} {}", t->width, t->height, what);
    }

    // ------------------------------------------------------------ texture streaming

    /** Bytes the streaming pool may hold: /texture/poolMB when set, else a third of the device-local heap's budget. */
    size_t streamingPoolBytes()
    {
        const double mb = PrefStore::get().value<double>("general", "/texture/poolMB", 0.0);
        if (mb > 0.0)
            return size_t(mb * 1024.0 * 1024.0);
        VkDeviceSize best = 0;
        const VkPhysicalDeviceMemoryProperties* props = nullptr;
        vmaGetMemoryProperties(vk.allocator, &props);
        if (vk.memoryBudget)
        {
            std::vector<VmaBudget> budgets(props->memoryHeapCount);
            vmaGetHeapBudgets(vk.allocator, budgets.data());
            for (uint32_t h = 0; h < props->memoryHeapCount; ++h)
                if (props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    best = std::max(best, budgets[h].budget);
        }
        else
            for (uint32_t h = 0; h < props->memoryHeapCount; ++h)
                if (props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    best = std::max(best, props->memoryHeaps[h].size);
        return best ? size_t(best / 3) : size_t(1) << 30;
    }

    /** Moves a texture's image, slot and the material sets that bind it to the frame, to be freed once it is done. */
    void retireTexture(Frame& f, uint64_t key)
    {
        auto it = textures.find(key);
        if (it == textures.end())
            return;
        if (it->second.image.image)
            f.retiredImages.push_back(it->second.image);
        if (it->second.slot != kNoSlot)
            f.retiredSlots.push_back(it->second.slot);
        textures.erase(it);
        bool setsGone = false;
        for (auto s = materialSets.begin(); s != materialSets.end();)
            if (std::ranges::find(s->first, key) != s->first.end())
            {
                f.retiredSets.push_back(s->second.set);
                s = materialSets.erase(s);
                setsGone = true;
            }
            else
                ++s;
        // Kept records bind material sets directly; the bindless path reads slots from the frame's table instead.
        if (setsGone)
            for (auto& [id, v] : viewports)
                v->keptRecordsValid = false;
    }

    /** Uploads the levels a read brought in as the texture's image, replacing the one it had. */
    bool installStreamed(VkCommandBuffer cmd, Frame& f, const TextureImage& t, streaming::Loaded& l)
    {
        LILA_ZONE();
        if (!l.ok || l.file.levels.empty())
            return false;
        TextureImage level;
        level.width = l.file.levels.front().width;
        level.height = l.file.levels.front().height;
        level.format = t.format;
        level.srgb = t.srgb;
        level.key = t.key;
        if (dds::isBlockCompressed(l.file.format))
        {
            level.blocks = l.file.format;
            level.mipLevels = int(l.file.levels.size());
            level.rgba.assign(l.file.data.begin(), l.file.data.end());
        }
        else
        {
            // Uncompressed chains upload their top level; the GPU makes the rest.
            const dds::Level& top = l.file.levels.front();
            level.rgba.assign(l.file.data.begin() + std::ptrdiff_t(top.offset), l.file.data.begin() + std::ptrdiff_t(top.offset + top.size));
            if (l.file.format == dds::Format::RGBA16F)
                level.format = TextureFormat::RGBA16F;
        }
        retireTexture(f, t.key);
        if (!uploadTexture(cmd, f, level))
            return false;
        streamed[t.key].resident = l.level;
        return true;
    }

    /** A streamed texture this frame draws: its tail on first use, and at once the level it needs in an offscreen frame. */
    void prepareStreamed(VkCommandBuffer cmd, Frame& f, const TexturePtr& t)
    {
        StreamResidency& r = streamed[t->key];
        if (!r.texture)
            r.texture = t;
        const auto want = frameWanted.find(t->key);
        const int last = t->stream->mipLevels - 1;
        if (frameOffscreen && want != frameWanted.end() && (r.resident < 0 || std::min(want->second, last) < r.resident))
        {
            streaming::Loaded l = streaming::read(*t, std::min(want->second, last));
            if (installStreamed(cmd, f, *t, l))
                return;
        }
        if (r.resident >= 0)
            return;
        streaming::Loaded l = streaming::read(*t, streaming::tailLevel(*t, 128));
        if (!installStreamed(cmd, f, *t, l))
        {
            log::warn("render: can't read the streamed texture {}", t->stream->file.string());
            r.resident = last + 1;
        }
    }

    /** What this frame shows of each streamed texture, for prepareStreamed and updateStreaming. */
    void noteStreamingWants(const FrameState& s, int viewportHeight)
    {
        frameWanted.clear();
        const double bias = PrefStore::get().value<double>("general", "/texture/streamingBias", 0.0);
        streaming::neededDensity(s, viewportHeight, uvDensities, [&](const TexturePtr& t, double uvPerPixel) {
            const int level = std::max(0, streaming::levelFor(uvPerPixel * double(std::max(t->width, t->height))) + int(bias));
            auto [it, added] = frameWanted.try_emplace(t->key, level);
            if (!added)
                it->second = std::min(it->second, level);
            StreamResidency& r = streamed[t->key];
            if (!r.texture)
                r.texture = t;
            if (r.wantedFrame == 0 || r.wantedFrame + 2 < frameCounter)
                r.wanted = level;
            else
                r.wanted = std::min(r.wanted, level);
            r.wantedFrame = frameCounter;
        });
    }

    /**
     * Lands finished reads, then asks for the levels the recent frames want: coarser all together while the total would
     * pass the pool, and coarser for a texture shown smaller for a while or when over the pool.
     */
    void updateStreaming(VkCommandBuffer cmd, Frame& f)
    {
        LILA_ZONE();
        if (!streamLoader)
            streamLoader = std::make_unique<streaming::Loader>();
        for (streaming::Loaded& l : streamLoader->take())
        {
            auto it = streamed.find(l.key);
            if (it == streamed.end() || it->second.requested != l.level)
                continue;
            it->second.requested = -1;
            if (!installStreamed(cmd, f, *it->second.texture, l))
                log::warn("render: can't read the streamed texture {}", it->second.texture->stream->file.string());
        }
        const uint64_t recent = frameCounter > 120 ? frameCounter - 120 : 0;
        const size_t pool = streamingPoolBytes();
        int bias = 0;
        for (; bias < 12; ++bias)
        {
            size_t total = 0;
            for (const auto& [key, r] : streamed)
                if (r.wantedFrame >= recent && r.texture)
                    total += streaming::residentBytes(*r.texture, std::min(r.wanted + bias, r.texture->stream->mipLevels - 1));
            if (total <= pool)
                break;
        }
        const bool tight = bias > 0;
        for (auto& [key, r] : streamed)
        {
            if (!r.texture || r.resident < 0 || r.requested >= 0 || r.wantedFrame < recent)
                continue;
            const int target = std::min(r.wanted + bias, r.texture->stream->mipLevels - 1);
            if (target < r.resident)
            {
                r.requested = target;
                r.coarserSince = 0;
                streamLoader->request(r.texture, target);
            }
            else if (target > r.resident)
            {
                if (!r.coarserSince)
                    r.coarserSince = frameCounter;
                // Shown smaller: wait a while before dropping levels, unless the pool needs the memory now.
                if (tight || frameCounter - r.coarserSince > 600)
                {
                    r.requested = target;
                    r.coarserSince = 0;
                    streamLoader->request(r.texture, target);
                }
            }
            else
                r.coarserSince = 0;
        }
    }

    /** True while reads are running or waiting to land, so the viewports keep drawing until they show. */
    bool streamingBusy() const { return streamLoader && streamLoader->pending() > 0; }

    /** Uploads every map this frame's materials use for the first time, then writes the frame's texture table. Runs before rendering begins. */
    /** The draws' material maps, each once, in first-use order with their placeholders, and the distinct textures among them. */
    static void collectMaps(const FrameState& s, std::vector<std::pair<TexturePtr, uint64_t>>& maps, std::vector<TexturePtr>& textures)
    {
        maps.clear();
        textures.clear();
        std::set<std::pair<const void*, uint64_t>> seenMaps;
        std::unordered_set<const void*> seenTextures;
        std::unordered_set<const void*> seenLists;
        auto addTexture = [&](const TexturePtr& t) {
            if (seenTextures.insert(t.get()).second)
                textures.push_back(t);
        };
        auto addMap = [&](const TexturePtr& t, uint64_t placeholder) {
            if (t && seenMaps.insert({t.get(), placeholder}).second)
                maps.emplace_back(t, placeholder);
        };
        for (const MeshDraw& d : s.meshes)
        {
            if (!(d.flags & DrawShaded) || d.materials.empty() || !seenLists.insert(&d.materials.list()).second)
                continue;
            for (const Material& mat : d.materials)
            {
                for (const TexturePtr* t : {&mat.baseColorMap, &mat.normalMap, &mat.ormMap, &mat.emissiveMap, &mat.style.strokeMap})
                    addTexture(*t);
                if (mat.style.model == ShadingModel::Extended)
                    for (const TexturePtr& t : mat.ext.maps)
                        if (t)
                        {
                            addTexture(t);
                            addMap(t, kWhiteLinearKey);
                        }
                addMap(mat.baseColorMap, kWhiteSrgbKey);
                addMap(mat.normalMap, kFlatNormalKey);
                addMap(mat.ormMap, kWhiteLinearKey);
                addMap(mat.emissiveMap, kWhiteSrgbKey);
                if (mat.style.strokeMap && !mat.style.strokeMap->isUdimSet())
                    addMap(mat.style.strokeMap, kWhiteLinearKey);
            }
        }
    }

    /** The meshes' maps and textures with the heightfields' materials and paint layers added, each once. */
    static void heightfieldMaps(const FrameState& s, const std::vector<std::pair<TexturePtr, uint64_t>>& meshMaps, const std::vector<TexturePtr>& meshTextures,
                                std::vector<std::pair<TexturePtr, uint64_t>>& maps, std::vector<TexturePtr>& textures)
    {
        maps = meshMaps;
        textures = meshTextures;
        std::set<std::pair<const void*, uint64_t>> seenMaps;
        for (const auto& [t, placeholder] : maps)
            seenMaps.insert({t.get(), placeholder});
        std::unordered_set<const void*> seenTextures;
        for (const TexturePtr& t : textures)
            seenTextures.insert(t.get());
        auto add = [&](const TexturePtr& t, uint64_t placeholder) {
            if (!t)
                return;
            if (seenTextures.insert(t.get()).second)
                textures.push_back(t);
            if (seenMaps.insert({t.get(), placeholder}).second)
                maps.emplace_back(t, placeholder);
        };
        for (const HeightfieldDraw& d : s.heightfields)
        {
            for (const Material& mat : d.materials)
            {
                add(mat.baseColorMap, kWhiteSrgbKey);
                add(mat.normalMap, kFlatNormalKey);
                add(mat.ormMap, kWhiteLinearKey);
                add(mat.emissiveMap, kWhiteSrgbKey);
                if (mat.style.strokeMap && !mat.style.strokeMap->isUdimSet())
                    add(mat.style.strokeMap, kWhiteLinearKey);
            }
            for (const HeightfieldLayer& l : d.layers)
            {
                add(l.baseColorMap, kWhiteSrgbKey);
                add(l.normalMap, kFlatNormalKey);
            }
        }
    }

    void prepareTextures(VkCommandBuffer cmd, Frame& f, const FrameState& s, Viewport* v, uint32_t viewportHeight)
    {
        LILA_ZONE();

        std::vector<std::pair<TexturePtr, uint64_t>> scratchMaps;
        std::vector<TexturePtr> scratchTextures;
        if (v && !v->keptMapsValid)
        {
            collectMaps(s, v->keptMaps, v->keptTextures);
            v->keptMapsValid = true;
        }
        else if (!v)
            collectMaps(s, scratchMaps, scratchTextures);
        const auto& meshMaps = v ? v->keptMaps : scratchMaps;
        const auto& meshTextures = v ? v->keptTextures : scratchTextures;
        std::vector<std::pair<TexturePtr, uint64_t>> withHeightfields;
        std::vector<TexturePtr> withHeightfieldTextures;
        if (!s.heightfields.empty())
            heightfieldMaps(s, meshMaps, meshTextures, withHeightfields, withHeightfieldTextures);
        const auto& maps = s.heightfields.empty() ? meshMaps : withHeightfields;
        const auto& unique = s.heightfields.empty() ? meshTextures : withHeightfieldTextures;

        frameUsesVt = false;
        if (bindless)
        {
            std::vector<compute::Buffer> staging;
            vt::recordFrame(vk, cmd, staging);
            for (const compute::Buffer& b : staging)
                f.staging.push_back({b.buffer, b.alloc});
        }

        frameOffscreen = !v;
        noteStreamingWants(s, int(viewportHeight));
        if (!frameOffscreen)
            updateStreaming(cmd, f);
        for (const TexturePtr& t : unique)
            prepareTexture(cmd, f, t, "texture");
        for (const ImagePlaneDraw& p : s.imagePlanes)
            prepareTexture(cmd, f, p.image, "image plane");
        prepareTexture(cmd, f, s.externalColor, "viewport renderer image");
        prepareTexture(cmd, f, s.externalDepth, "viewport renderer depth");
        writeTextureTable(f, s, maps);
    }

    /** The bindless slot a texture key samples, its placeholder's when it has none. */
    uint32_t slotOf(uint64_t key, uint64_t placeholder)
    {
        auto it = textures.find(key);
        if (it != textures.end() && it->second.slot != kNoSlot)
            return it->second.slot;
        it = textures.find(placeholder);
        return it != textures.end() && it->second.slot != kNoSlot ? it->second.slot : 0;
    }

    /**
     * The frame's table handle for a map, added on first use: one entry holding the slot for a plain texture, or for a
     * UDIM set a header (kUdimEntry | rows), the placeholder's slot, then ten slots per row of tiles (U 0..9).
     */
    uint32_t tableHandle(const TexturePtr& t, uint64_t placeholder)
    {
        if (!t)
            return kNoHandle;
        auto [it, added] = frameHandles.try_emplace({t->key, placeholder}, kNoHandle);
        if (!added)
            return it->second;
        const uint32_t handle = uint32_t(frameTable.size());
        const uint32_t fallback = slotOf(placeholder, placeholder);
        if (t->vt)
            vt::tableEntry(*t, frameTable, [&](const TexturePtr& chunk) { return slotOf(chunk->key, placeholder); });
        else if (!t->isUdimSet())
            frameTable.push_back(slotOf(textureKey(t, placeholder), placeholder));
        else
        {
            int rows = 1;
            for (const UdimTile& tile : t->tiles)
                if (tile.udim >= 1001)
                    rows = std::max(rows, (tile.udim - 1001) / 10 + 1);
            rows = std::min(rows, 100);
            frameTable.push_back(kUdimEntry | uint32_t(rows));
            frameTable.push_back(fallback);
            const size_t first = frameTable.size();
            frameTable.resize(first + size_t(rows) * 10, fallback);
            for (const UdimTile& tile : t->tiles)
            {
                const int index = tile.udim - 1001;
                if (index >= 0 && index < rows * 10 && tile.image && !tile.image->isUdimSet())
                    frameTable[first + size_t(index)] = slotOf(textureKey(tile.image, placeholder), placeholder);
            }
        }
        if (handle >= kNoHandle)
        {
            if (!warnedTable)
                log::warn("render: too many material maps in one frame, so some draw without textures");
            warnedTable = true;
            frameTable.resize(handle);
            return it->second = kNoHandle;
        }
        return it->second = handle;
    }

    /** Builds the table every bindless draw this frame reads its maps through and copies it into the frame's buffer. */
    void writeTextureTable(Frame& f, const FrameState& s, const std::vector<std::pair<TexturePtr, uint64_t>>& maps)
    {
        frameTable.clear();
        frameHandles.clear();
        frameStyles.clear();
        frameGrunge.clear();
        grungePatches.clear();
        // The virtual texture feedback header, filled in once the frame knows its feedback buffer.
        frameTable.assign(vt::kTableHeaderWords, 0u);
        if (bindless)
            for (const auto& [map, placeholder] : maps)
                tableHandle(map, placeholder);
        writeStyles(s);
        if (frameTable.size() <= vt::kTableHeaderWords)
            frameTable.push_back(slotOf(kWhiteSrgbKey, kWhiteSrgbKey));
        const size_t bytes = frameTable.size() * sizeof(uint32_t);
        if (f.table.size < bytes)
        {
            // The frame's fence has signalled, so nothing reads the old table any more.
            compute::destroy(vk, f.table);
            try
            {
                f.table = compute::makeBuffer(vk, std::max<size_t>(bytes * 2, 4096), 0, compute::Host::Write);
            }
            catch (const std::exception& e)
            {
                log::error("render: {}", e.what());
                frameTableAddress = 0;
                return;
            }
        }
        std::memcpy(f.table.mapped, frameTable.data(), bytes);
        vmaFlushAllocation(vk.allocator, f.table.alloc, 0, VK_WHOLE_SIZE);
        frameTableAddress = f.table.address;
    }

    /**
     * Whether mesh wires and the grid draw in the frame pass, after temporal AA, rather than with the scene: one-pixel lines
     * don't survive the jitter and history blend, and flicker as the camera moves.
     */
    bool wiresAfterTaa(const FrameState& s) const { return (s.taa || s.accumulateOnly) && taaPipeline && !s.externalScene; }

    /** Whether shaded meshes draw their wire in their own shader, which puts it under temporal AA with the scene. */
    bool shaderWireFor(const FrameState& s) const { return meshWirePipeline != VK_NULL_HANDLE && !wiresAfterTaa(s); }

    /**
     * Groups the frame's mesh draws for instancing and writes their placements into the frame's instance buffer. kept, a
     * view's batches from its last frame, is reused when reuse says this frame draws the same list, and refreshed otherwise.
     */
    void writeInstances(Frame& f, const FrameState& s, DrawBatches* kept = nullptr, bool reuse = false)
    {
        LILA_ZONE();

        if (kept && reuse)
        {
            rebind(*kept, s.meshes.list());
            frameBatches = *kept;
        }
        else
        {
            frameBatches = batchDraws(s, shaderWireFor(s));
            if (kept)
                *kept = frameBatches;
        }
        frameInstanceAddress = 0;
        const size_t bytes = std::max<size_t>(frameBatches.instances.size(), 1) * sizeof(GpuInstance);
        if (f.instances.size < bytes)
        {
            // The frame's fence has signalled, so nothing reads the old buffer any more.
            compute::destroy(vk, f.instances);
            try
            {
                f.instances = compute::makeBuffer(vk, std::max<size_t>(bytes * 2, 64 * sizeof(GpuInstance)), 0, compute::Host::Write);
            }
            catch (const std::exception& e)
            {
                log::error("render: {}", e.what());
                frameBatches = {};
                return;
            }
        }
        if (s.renderOrigin != glm::dvec3(0.0))
            rebaseInstances(frameBatches, s.renderOrigin);
        if (!frameBatches.instances.empty())
        {
            std::memcpy(f.instances.mapped, frameBatches.instances.data(), frameBatches.instances.size() * sizeof(GpuInstance));
            vmaFlushAllocation(vk.allocator, f.instances.alloc, 0, VK_WHOLE_SIZE);
        }
        frameInstanceAddress = f.instances.address;
    }

    void initAtmosphere()
    {
        LILA_ZONE();
        aerialLayout = compute::pipelineLayout(vk, sizeof(AerialPush), VK_SHADER_STAGE_COMPUTE_BIT);
        if (VkShaderModule mod = module(loadSpirv("atmosphere.spv")))
        {
            aerialPipeline = buildCompute(aerialLayout, mod, "aerialCS");
            vkDestroyShaderModule(vk.device, mod, nullptr);
        }
    }

    void initVolumes()
    {
        LILA_ZONE();
        volumeLayout = compute::pipelineLayout(vk, sizeof(VolumePush), VK_SHADER_STAGE_COMPUTE_BIT, std::span(&aoComputeLayout, 1));
    }

    /** Builds the ray march on the first frame that has a volume to draw; some drivers crash compiling it. */
    void ensureVolumePipeline()
    {
        if (volumesTried || vk.basic)
            return;
        volumesTried = true;
        if (driverGuard::blocked(kVolumesGuard))
            return;
        LILA_ZONE();
        if (VkShaderModule mod = module(loadSpirv("volume.spv")))
        {
            {
                driverGuard::Scope guard(kVolumesGuard);
                volumePipeline = buildCompute(volumeLayout, mod, "volumeCS");
            }
            vkDestroyShaderModule(vk.device, mod, nullptr);
        }
        driverGuard::setOutcome(kVolumesGuard, volumePipeline != VK_NULL_HANDLE);
    }

    void destroyVolumes()
    {
        if (volumePipeline)
            vkDestroyPipeline(vk.device, volumePipeline, nullptr);
        if (volumeLayout)
            vkDestroyPipelineLayout(vk.device, volumeLayout, nullptr);
        volumePipeline = VK_NULL_HANDLE;
        volumesTried = false;
        volumeLayout = VK_NULL_HANDLE;
        for (auto& [key, grid] : volumeGrids)
            compute::destroy(vk, grid.buffer);
        volumeGrids.clear();
    }

    bool volumesDrawn(const Viewport& v, const FrameState& s) const
    {
        return !s.volumes.empty() && volumePipeline && prepassPipeline && v.volumeSet && !s.xray && !s.externalScene;
    }

    /**
     * The frame's volumes: grids uploaded when new and their parameters (the path tracer reads them too), and the result
     * buffer the meshes read when the viewport ray marches them.
     */
    void prepareVolumes(Frame& f, const Viewport& v, const FrameState& s)
    {
        frameVolumeOut = frameVolumeParams = 0;
        frameVolumeCount = 0;
        if (s.volumes.empty() || s.externalScene)
            return;
        ensureVolumePipeline();
        const bool marched = volumesDrawn(v, s);
        LILA_ZONE();
        const uint32_t w = (v.extent.width + 1) / 2, h = (v.extent.height + 1) / 2;
        std::vector<GpuVolume> params;
        try
        {
            for (const VolumeDraw& d : s.volumes)
            {
                if (!d.values || d.values->empty())
                    continue;
                auto upload = [&](const std::shared_ptr<const std::vector<float>>& values) {
                    VolumeGrid& grid = volumeGrids[values.get()];
                    if (!grid.buffer.buffer)
                    {
                        grid.values = values;
                        grid.buffer = compute::hostBuffer(vk, values->data(), values->size() * sizeof(float));
                    }
                    grid.lastFrame = frameCounter;
                    return grid.buffer.address;
                };
                GpuVolume g{};
                g.worldToIndex = glm::mat4(glm::inverse(d.indexToWorld));
                const glm::vec3 sigmaT = (d.scatter + d.absorption) * d.density;
                float majorant = std::max({sigmaT.r, sigmaT.g, sigmaT.b}) * d.peak;
                g.scatter = glm::vec4(d.scatter * d.density, d.anisotropy);
                g.absorb = glm::vec4(d.absorption * d.density, 0.0f);
                g.emission = glm::vec4(d.emission * d.density, 0.0f);
                g.values = upload(d.values);
                if (d.heat && d.heat->size() == d.values->size())
                {
                    g.heat = upload(d.heat);
                    g.fire = glm::vec4(d.heatTint * d.heatIntensity, d.heatTemperature);
                    // The path tracer gathers fire at tentative collisions: at least one a voxel, even where there is no smoke.
                    const double voxel = std::cbrt(std::abs(glm::determinant(glm::dmat3(d.indexToWorld))));
                    majorant = std::max(majorant, float(1.0 / std::max(voxel, 1e-6)));
                }
                g.dims = glm::vec4(glm::vec3(d.dims), majorant);
                params.push_back(g);
            }
            if (params.empty())
                return;
            const size_t bytes = params.size() * sizeof(GpuVolume);
            if (f.volumeParams.size < bytes)
            {
                compute::destroy(vk, f.volumeParams);
                f.volumeParams = compute::makeBuffer(vk, kMaxVolumes * sizeof(GpuVolume), 0, compute::Host::Write);
            }
            const size_t outBytes = size_t(w) * h * sizeof(glm::vec4);
            if (marched && f.volumeOut.size < outBytes)
            {
                compute::destroy(vk, f.volumeOut);
                f.volumeOut = compute::makeBuffer(vk, outBytes, 0, compute::Host::None);
            }
        }
        catch (const std::exception& e)
        {
            log::error("render: volumes: {}", e.what());
            return;
        }
        std::memcpy(f.volumeParams.mapped, params.data(), params.size() * sizeof(GpuVolume));
        vmaFlushAllocation(vk.allocator, f.volumeParams.alloc, 0, VK_WHOLE_SIZE);
        frameVolumeParams = f.volumeParams.address;
        frameVolumeOut = marched ? f.volumeOut.address : 0;
        frameVolumeCount = uint32_t(params.size());
        frameVolumeWidth = w;
        frameVolumeHeight = h;
        // Grids no frame has used for a while are gone from every frame in flight.
        std::erase_if(volumeGrids, [&](auto& e) {
            if (frameCounter - e.second.lastFrame < 16)
                return false;
            compute::destroy(vk, e.second.buffer);
            return true;
        });
    }

    /** volume.slang over the prepass depth, finished before the scene's fragments read it. */
    void recordVolumes(VkCommandBuffer cmd, Viewport& v, const FrameState& s, const glm::dmat4& viewProj)
    {
        if (!frameVolumeOut)
            return;
        LILA_ZONE();
        VolumePush p{};
        p.invViewProj = glm::mat4(glm::inverse(viewProj));
        p.volumes = frameVolumeParams;
        p.out = frameVolumeOut;
        p.lights = frameLightAddress;
        p.lightCount = frameLightCount;
        p.volumeCount = frameVolumeCount;
        p.size = glm::vec4(float(frameVolumeWidth), float(frameVolumeHeight), float(v.extent.width), float(v.extent.height));
        const glm::vec3 ambient = s.lighting == FrameState::Lighting::Environment && envLoaded ? envAmbient * s.envIntensity : glm::vec3(0.3f);
        p.ambient = glm::vec4(ambient, float(frameCounter % 4096));
        p.eye = glm::vec4(glm::vec3(s.eye), s.proj[3][3] == 0.0 ? 1.0f : 0.0f);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumePipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeLayout, 0, 1, &v.volumeSet, 0, nullptr);
        vkCmdPushConstants(cmd, volumeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, (frameVolumeWidth + 7) / 8, (frameVolumeHeight + 7) / 8, 1);
        compute::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }

    void destroyAtmosphere()
    {
        if (aerialPipeline)
            vkDestroyPipeline(vk.device, aerialPipeline, nullptr);
        if (aerialLayout)
            vkDestroyPipelineLayout(vk.device, aerialLayout, nullptr);
        aerialPipeline = VK_NULL_HANDLE;
        aerialLayout = VK_NULL_HANDLE;
    }

    static float aerialDepthKm(const FrameState& s)
    {
        // Shrinks with a scaled-down atmosphere so a small globe keeps its haze slices; Earth-sized and larger keep the full depth.
        return s.atmosphere ? kAerialDepthKm * float(s.atmosphere->settings.lengthUnit()) : 0.0f;
    }

    /** The sky atmosphere's block for this frame: its tables when the settings changed, the camera and sun every frame. */
    void prepareAtmosphere(Frame& f, const FrameState& s)
    {
        frameAtmosphereAddress = 0;
        frameAerialAddress = 0;
        if (!s.atmosphere || s.lighting == FrameState::Lighting::Flat)
            return;
        const AtmosphereFrame& a = *s.atmosphere;
        if (atmosphereLutSettings != a.settings)
        {
            LILA_ZONE_N("Atmosphere tables");
            atmosphereLuts = buildAtmosphereLuts(a.settings);
            atmosphereLutSettings = a.settings;
        }
        const std::vector<glm::vec4> block = packAtmosphere(a, atmosphereLuts, s.eye + s.renderOrigin);
        const size_t bytes = block.size() * sizeof(glm::vec4);
        constexpr size_t aerialBytes = size_t(kAerialSize) * kAerialSize * kAerialSlices * 2 * sizeof(glm::vec4);
        try
        {
            if (f.atmosphere.size < bytes)
            {
                compute::destroy(vk, f.atmosphere);
                f.atmosphere = compute::makeBuffer(vk, bytes, 0, compute::Host::Write);
                f.atmosphereTables.reset();
            }
            if (!f.aerial.buffer && aerialPipeline)
                f.aerial = compute::makeBuffer(vk, aerialBytes, 0, compute::Host::None);
        }
        catch (const std::exception& e)
        {
            log::error("render: {}", e.what());
            return;
        }
        // The tables only change with the settings; the header carries the camera and sun.
        const bool tables = f.atmosphereTables != a.settings;
        std::memcpy(f.atmosphere.mapped, block.data(), tables ? bytes : sizeof(GpuAtmosphere));
        vmaFlushAllocation(vk.allocator, f.atmosphere.alloc, 0, tables ? VK_WHOLE_SIZE : sizeof(GpuAtmosphere));
        f.atmosphereTables = a.settings;
        frameAtmosphereAddress = f.atmosphere.address;
        frameAerialAddress = f.aerial.buffer ? f.aerial.address : 0;
    }

    /** The aerial perspective froxels for this frame's camera, ready before the scene's fragments read them. */
    void recordAerial(VkCommandBuffer cmd, const Frame& f, const FrameState& s)
    {
        if (!frameAerialAddress || !aerialPipeline)
            return;
        LILA_ZONE();
        AerialPush p{};
        p.invViewProj = glm::mat4(glm::inverse(s.proj * s.view));
        p.atmosphere = frameAtmosphereAddress;
        p.froxels = f.aerial.address;
        p.params = glm::vec4(aerialDepthKm(s), float(kAerialSize), float(kAerialSlices), 0.0f);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, aerialPipeline);
        vkCmdPushConstants(cmd, aerialLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, (kAerialSize + 7) / 8, (kAerialSize + 7) / 8, 1);
        compute::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }

    /** The frame's lights into its light buffer, handing shadow tiles to the first four that cast shadows. */
    void writeLights(Frame& f, const FrameState& s)
    {
        frameLightAddress = 0;
        frameLightCount = 0;
        framePlain = false;
        frameShadows.clear();
        frameRtLights.clear();
        const bool flat = s.lighting == FrameState::Lighting::Flat;
        const size_t count = flat ? 0 : std::min<size_t>(s.lights.size(), kMaxLights);
        const size_t bytes = (count + 1) * sizeof(GpuLight);
        if (f.lights.size < bytes)
        {
            compute::destroy(vk, f.lights);
            try
            {
                f.lights = compute::makeBuffer(vk, std::max<size_t>(bytes * 2, 16 * sizeof(GpuLight)), 0, compute::Host::Write);
            }
            catch (const std::exception& e)
            {
                log::error("render: {}", e.what());
                return;
            }
        }
        GpuFrame header{};
        const glm::dvec3 o = s.renderOrigin + s.eye;
        header.worldOffset = glm::vec4(float(wrapped(o.x, kWorldPatternPeriod)), float(wrapped(o.y, kWorldPatternPeriod)),
                                       float(wrapped(o.z, kWorldPatternPeriod)), 0.0f);
        if (s.fog.on)
        {
            header.fogColor = glm::vec4(s.fog.color * s.envIntensity, s.fog.density);
            header.fogParams = glm::vec4(s.fog.height, s.fog.falloff, s.fog.start, s.fog.sunScatter);
            header.fogExtra = glm::vec4(s.fog.anisotropy, s.zUp ? 2.0f : 1.0f, 0.0f, 0.0f);
        }
        header.atmosphere = frameAtmosphereAddress;
        header.aerial = frameAerialAddress;
        header.aerialParams = glm::vec4(aerialDepthKm(s), float(kAerialSize), float(kAerialSlices), 0.0f);
        header.volumes = frameVolumeOut;
        header.volumeParams = frameVolumeParams;
        header.volumeCount = frameVolumeCount;
        header.volumeWidth = frameVolumeWidth;
        header.volumeHeight = frameVolumeHeight;
        std::memcpy(f.lights.mapped, &header, sizeof(header));
        if (s.rtShadows && vk.rayQuery && rtShadowPipeline)
            for (size_t i = 0; i < count && frameRtLights.size() < 4; ++i)
                if (s.lights[i].castsShadows)
                    frameRtLights.push_back(uint32_t(i) + 1);
        auto* out = static_cast<GpuLight*>(f.lights.mapped) + 1;
        constexpr uint32_t tilesPerRow = kShadowAtlas / kShadowTile;
        // Heightfields are not in the acceleration structure, so they cast through a shadow map even for traced lights.
        const bool heightfieldCasters =
            heightfields.shadow && std::ranges::any_of(s.heightfields, [](const HeightfieldDraw& d) { return (d.flags & DrawShaded) != 0; });
        for (size_t i = 0; i < count; ++i)
        {
            const LightDraw& l = s.lights[i];
            GpuLight g{};
            // The kind in the low four bits, the lighting channels above: exact in a float up to 20 channels.
            g.position = glm::vec4(glm::vec3(l.position), float(uint32_t(l.kind) | ((l.lightingChannels & 0xFFFFFu) << 4)));
            g.direction = glm::vec4(glm::normalize(l.direction), l.range);
            g.radiance = glm::vec4(l.radiance, l.radius);
            g.cone = glm::vec4(l.cosOuter, 1.0f / std::max(l.cosInner - l.cosOuter, 1e-4f), l.width, l.height);
            g.right = glm::vec4(l.right, l.shadowTexel);
            const uint32_t tile = uint32_t(frameShadows.size());
            const bool traced = std::ranges::find(frameRtLights, uint32_t(i) + 1) != frameRtLights.end();
            if (l.shadows && tile < tilesPerRow * tilesPerRow && shadowPipeline && (!traced || heightfieldCasters))
            {
                g.shadow = glm::mat4(l.shadowViewProj);
                g.shadowDepth = l.shadowDepth;
                const float scale = float(kShadowTile) / float(kShadowAtlas);
                g.shadowRect = glm::vec4(float(tile % tilesPerRow) * scale, float(tile / tilesPerRow) * scale, scale, scale);
                frameShadows.push_back({tile, glm::mat4(l.shadowViewProj), traced});
            }
            out[i] = g;
        }
        vmaFlushAllocation(vk.allocator, f.lights.alloc, 0, VK_WHOLE_SIZE);
        frameLightAddress = f.lights.address;
        frameLightCount = uint32_t(count);
        framePlain = count == 0 && header.fogColor.w <= 0.0f && !header.atmosphere && !header.aerial && !header.volumes;
    }

    /** Depth from each shadow-casting light into its atlas tile, leaving the atlas ready for the mesh shader to sample. */
    void recordShadows(VkCommandBuffer cmd, const FrameState& s)
    {
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto depthWrite = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        if (frameShadows.empty())
        {
            barrier(cmd, shadowAtlas.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, fragment, 0, fragment, read,
                    VK_IMAGE_ASPECT_DEPTH_BIT);
            return;
        }
        LILA_ZONE();
        barrier(cmd, shadowAtlas.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, fragment, 0, depthStage, depthWrite,
                VK_IMAGE_ASPECT_DEPTH_BIT);
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth.imageView = shadowAtlas.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil = {0.0f, 0}; // reversed-Z
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {kShadowAtlas, kShadowAtlas}};
        ri.layerCount = 1;
        ri.pDepthAttachment = &depth;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 2, 1, &whiteAoSet, 0, nullptr);
        constexpr uint32_t tilesPerRow = kShadowAtlas / kShadowTile;
        cullCmd = VK_NULL_HANDLE;
        for (size_t view = 0; view < frameShadows.size(); ++view)
        {
            const auto& [tile, viewProj, heightfieldsOnly] = frameShadows[view];
            const VkViewport viewport{float(tile % tilesPerRow * kShadowTile), float(tile / tilesPerRow * kShadowTile), float(kShadowTile),
                                      float(kShadowTile), 0.0f, 1.0f};
            const VkRect2D scissor{{int32_t(tile % tilesPerRow * kShadowTile), int32_t(tile / tilesPerRow * kShadowTile)}, {kShadowTile, kShadowTile}};
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            VkDescriptorSet boundSet = VK_NULL_HANDLE;
            if (!heightfieldsOnly)
                for (SectionRecord& r : *frameRecords)
                    if (!r.translucent && !(frameBatches.shaded[r.batch].draw->flags & DrawNoCast))
                    {
                        // A draw offset is toward the camera; toward the light it would shadow the mesh's own surface.
                        MeshPush p = r.push;
                        p.eye.w = 0.0f;
                        emitSection(cmd, s, p, r.set, *r.mesh, r.section, frameBatches.shaded[r.batch].count, viewProj, boundSet);
                    }
            if (heightfields.count() > 0)
            {
                drawHeightfields(cmd, s, viewProj, whiteAoSet, HeightfieldPass::Shadow, int(view));
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline);
            }
        }
        vkCmdEndRendering(cmd);
        barrier(cmd, shadowAtlas.image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depthStage, depthWrite,
                fragment, read, VK_IMAGE_ASPECT_DEPTH_BIT);
    }

    /** Appends a style block per shaded draw section whose material uses a stylised shading model. */
    /** The table handles of an Extended material's maps, 0xffff where it has none. */
    std::array<uint32_t, kExtendedMaps> extendedHandles(const Material& m)
    {
        std::array<uint32_t, kExtendedMaps> h;
        for (uint32_t k = 0; k < kExtendedMaps; ++k)
        {
            const uint32_t handle = bindless ? mapHandle(m.ext.maps[k], kWhiteLinearKey) : kNoHandle;
            h[k] = handle == kNoHandle ? 0xffffu : handle;
        }
        return h;
    }

    void writeStyle(const void* draw, uint32_t slot, const MaterialStyle& style, const glm::vec3& boundsMin, const glm::vec3& boundsMax, bool zUp,
                    const void* extended = nullptr)
    {
        uint32_t stroke = 0xffffffffu;
        if (style.strokeMap && !style.strokeMap->isUdimSet() && textureKey(style.strokeMap, 0) != 0)
        {
            // The fixed-sampler path binds the sheet itself; bindless reads its slot through the table.
            auto it = frameHandles.find({style.strokeMap->key, kWhiteLinearKey});
            if (!bindless)
                stroke = 0;
            else if (it != frameHandles.end() && it->second != kNoHandle)
                stroke = it->second;
        }
        const auto block = style.model == ShadingModel::Extended && extended ? packExtended(static_cast<const Material*>(extended)->ext, extendedHandles(*static_cast<const Material*>(extended)))
                                                                 : packStyle(style, stroke, boundsMin, boundsMax, zUp);
        frameStyles[{draw, slot}] = uint32_t(frameTable.size());
        frameTable.insert(frameTable.end(), block.begin(), block.end());
    }

    /** The mesh whose vertex buffer a draw reads and that carries grunge masks for it, or null. */
    static const RenderMesh* grungeSource(const MeshDraw& d)
    {
        if (!d.mesh->grunge.empty())
            return d.mesh.get();
        if (d.mesh->shareVertices && !d.mesh->shareVertices->grunge.empty())
            return d.mesh->shareVertices.get();
        return nullptr;
    }

    void writeStyles(const FrameState& s)
    {
        for (const MeshDraw& d : s.meshes)
        {
            if (!(d.flags & DrawShaded) || !d.mesh)
                continue;
            const RenderMesh* grungeMesh = grungeSource(d);
            for (uint32_t slot = 0; slot < d.materials.size(); ++slot)
            {
                const Material& mat = d.materials[slot];
                const bool grunge = mat.grunge && grungeMesh;
                if (mat.style.model != ShadingModel::DefaultLit || grunge)
                    writeStyle(&d, slot, mat.style, d.mesh->boundsMin, d.mesh->boundsMax, s.zUp, &mat);
                if (grunge)
                {
                    // Right after the style block, where mesh.slang looks for it; the address is filled in once the mesh uploads.
                    frameGrunge.insert({&d, slot});
                    grungePatches.push_back({uint32_t(frameTable.size()), grungeMesh->key});
                    const auto block = packGrunge(*mat.grunge, 0);
                    frameTable.insert(frameTable.end(), block.begin(), block.end());
                }
            }
        }
        // A heightfield shades with slot 0, over bounds in its own space as its mesh's would be.
        for (const HeightfieldDraw& d : s.heightfields)
        {
            if (!(d.flags & DrawShaded) || d.materials.empty() || d.materials[0].style.model == ShadingModel::DefaultLit)
                continue;
            const glm::vec2 range = heightfields.heightRange(d);
            const glm::vec2 corner = d.origin + glm::vec2(float(std::max(d.nx - 1, 0)), float(std::max(d.nz - 1, 0))) * d.cell;
            writeStyle(&d, 0, d.materials[0].style, glm::vec3(d.origin.x, range.x, d.origin.y), glm::vec3(corner.x, range.y, corner.y), s.zUp);
        }
    }

    /** Points the frame's grunge blocks at their meshes' mask buffers, uploaded by prepareMeshes after the table was written. */
    void patchGrunge(Frame& f)
    {
        if (grungePatches.empty() || !frameTableAddress || !f.table.mapped)
            return;
        for (const auto& [word, key] : grungePatches)
        {
            auto it = meshCache.find(key);
            const VkDeviceAddress a = it != meshCache.end() ? it->second.grunge.address : 0;
            frameTable[word] = uint32_t(a);
            frameTable[word + 1] = uint32_t(a >> 32);
            std::memcpy(static_cast<uint32_t*>(f.table.mapped) + word, &frameTable[word], 2 * sizeof(uint32_t));
        }
        vmaFlushAllocation(vk.allocator, f.table.alloc, 0, VK_WHOLE_SIZE);
    }

    /** Uploads the meshes this frame draws for the first time into device memory. Runs before rendering begins. */
    /** known: the draws are the last frame's, whose meshes that frame already uploaded. */
    void prepareMeshes(VkCommandBuffer cmd, Frame& f, const FrameState& s, bool known = false)
    {
        LILA_ZONE();

        const size_t staged = f.staging.size();
        if (!known)
            for (const MeshDraw& d : s.meshes)
                if (d.mesh && !meshCache.contains(d.mesh->key))
                    gpuMesh(d.mesh, cmd, &f);
        for (const PointDraw& p : s.points)
            if (p.cloud && !p.cloud->points.empty() && !pointCache.contains(p.cloud->key))
            {
                GpuPoints g;
                g.buffer = deviceBuffer(cmd, f, p.cloud->points.data(), p.cloud->points.size() * sizeof(PointVertex),
                                        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
                VkBufferDeviceAddressInfo bai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
                bai.buffer = g.buffer.buffer;
                g.address = vkGetBufferDeviceAddress(vk.device, &bai);
                g.count = uint32_t(p.cloud->points.size());
                g.keep = p.cloud;
                pointCache.emplace(p.cloud->key, std::move(g));
            }
        for (const StrandDraw& d : s.strands)
            if (d.cloud && d.cloud->layout && !d.cloud->layout->segments.empty())
                uploadStrands(cmd, f, *d.cloud, d.cloud);
        uploadChunks(cmd, f, s);
        uploadSplats(cmd, f, s);
        if (f.staging.size() != staged)
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }

    // ---------------------------------------------------------------- path-traced view

    /** The versions of every GPU image the frame's materials sample, so painting starts the path tracer over. */
    uint64_t textureVersions(const FrameState& s) const
    {
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
        auto add = [&](const TexturePtr& t) {
            if (!t)
                return;
            if (t->gpu)
                mix(t->gpu->version());
            for (const UdimTile& tile : t->tiles)
                if (tile.image && tile.image->gpu)
                    mix(tile.image->gpu->version());
            if (t->vt)
                mix(t->vt->contentVersion());
        };
        for (const MeshDraw& d : s.meshes)
            for (const Material& mat : d.materials)
                for (const TexturePtr* t : {&mat.baseColorMap, &mat.normalMap, &mat.ormMap, &mat.emissiveMap, &mat.heightMap})
                    add(*t);
        return h;
    }

    /**
     * The path-traced view, when the frame asks for one and the GPU can trace rays: traces into the view's sums and makes
     * s an external renderer's frame showing the result. more is set while it hasn't converged.
     */
    bool recordPathTrace(VkCommandBuffer cmd, Frame& f, Viewport& v, FrameState& s, bool& more)
    {
        more = false;
        if (!s.pathTrace.on || s.externalScene || s.xray || !vk.rayQuery || !bindless || !envLoaded || !frameTableAddress || !frameRecords)
            return false;
        if (!pathTracer.ready() && !pathTracer.init(vk, bindlessLayout))
            return false;
        LILA_ZONE();
        if (!buildSceneTlas(cmd, f) || frameTlasBatches.size() != frameTraceInstances.size())
            return false;
        std::vector<PtSection> sections;
        std::vector<glm::uvec2> batchSections(frameBatches.shaded.size(), glm::uvec2(0));
        for (const SectionRecord& r : *frameRecords)
        {
            if (r.batch >= batchSections.size())
                continue;
            glm::uvec2& range = batchSections[r.batch];
            if (range.y == 0)
                range.x = uint32_t(sections.size());
            ++range.y;
            const MeshPush& p = r.push;
            PtSection ps;
            ps.firstTriangle = r.section.firstIndex / 3;
            ps.triangleCount = r.section.indexCount / 3;
            ps.flags = p.flags;
            ps.sampling = p.sampling;
            ps.base = p.base;
            ps.surface = p.surface;
            const MeshDraw& d = *frameBatches.shaded[r.batch].draw;
            const Material* mat = r.section.material < d.materials.size() ? &d.materials[r.section.material] : nullptr;
            ps.emissive = glm::vec4(p.emissive, mat ? float(uint32_t(mat->style.model)) : 0.0f);
            ps.maps = glm::uvec4(p.maps[0], p.maps[1], 0xffffffffu, 0xffffffffu);
            if (mat)
                extendedSection(*mat, ps);
            sections.push_back(ps);
        }
        std::vector<PtInstance> instances(frameTraceInstances.size());
        for (size_t i = 0; i < instances.size(); ++i)
        {
            const TraceInstance& t = frameTraceInstances[i];
            PtInstance& pi = instances[i];
            pi.vertices = t.vertices;
            pi.indices = t.indices;
            for (int r = 0; r < 3; ++r)
                pi.rows[r] = t.rows[r];
            const glm::uvec2 range = frameTlasBatches[i] < batchSections.size() ? batchSections[frameTlasBatches[i]] : glm::uvec2(0);
            pi.firstSection = range.x;
            pi.sectionCount = range.y;
            // The cast flag is here only so that changing it restarts the accumulation.
            if (frameTlasBatches[i] < frameBatches.shaded.size())
            {
                const uint32_t drawFlags = frameBatches.shaded[frameTlasBatches[i]].draw->flags;
                pi.sectionCount |= ((drawFlags & DrawNoReceive) ? 0x80000000u : 0u) | ((drawFlags & DrawNoCast) ? 0x40000000u : 0u);
            }
            const glm::vec4 tint = i < frameTlasTints.size() ? frameTlasTints[i] : glm::vec4(0.0f);
            pi.tint[0] = glm::packHalf2x16(glm::vec2(tint.r, tint.g));
            pi.tint[1] = glm::packHalf2x16(glm::vec2(tint.b, tint.a));
        }

        PathTracer::Inputs in;
        in.tlas = tlas;
        in.instances = instances;
        in.sections = sections;
        in.textureTable = frameTableAddress;
        in.lights = frameLightAddress;
        in.lightCount = frameLightCount;
        in.bindlessSet = bindlessSet;
        in.envView = envCube.view;
        in.envSampler = envSampler;
        in.extent = v.extent;
        in.settings = s.pathTrace;
        const glm::dmat4 viewProj = s.proj * s.view;
        PtParams& p = in.params;
        p.invViewProj = glm::mat4(glm::inverse(viewProj));
        p.eye = glm::vec4(glm::vec3(s.eye), s.proj[3][3] == 1.0 ? 1.0f : 0.0f);
        const glm::vec3 right(float(s.view[0][0]), float(s.view[1][0]), float(s.view[2][0]));
        const glm::vec3 up(float(s.view[0][1]), float(s.view[1][1]), float(s.view[2][1]));
        const glm::vec3 forward(-float(s.view[0][2]), -float(s.view[1][2]), -float(s.view[2][2]));
        p.camRight = glm::vec4(right, std::max(s.lensRadius, 0.0f));
        p.camUp = glm::vec4(up, std::max(s.focusDistance, 1e-3f));
        p.camForward = glm::vec4(forward, s.exposure);
        const glm::vec4 env = envParams(s);
        p.env = glm::vec4(env.x, env.y, env.z, std::clamp(s.envLightSaturation, 0.0f, 1.0f));
        p.envExtra = glm::vec4(s.zUp ? 1.0f : 0.0f, s.envBackgroundExposure, s.envBackground ? 1.0f : 0.0f, envMaxLod);
        p.flags.y = uint32_t(s.post.tonemapper);
        p.flags.z = uint32_t(std::max(s.post.agxLook, 0));
        p.misc.x = s.gamma;
        p.misc.z = s.transparentBackground ? 1.0f : 0.0f;
        uint64_t sig = 1469598103934665603ull;
        auto mix = [&](const void* data, size_t bytes) {
            const auto* b = static_cast<const uint8_t*>(data);
            for (size_t i = 0; i < bytes; ++i)
                sig = (sig ^ b[i]) * 1099511628211ull;
        };
        mix(instances.data(), instances.size() * sizeof(PtInstance));
        mix(sections.data(), sections.size() * sizeof(PtSection));
        mix(&blasEpoch, sizeof(blasEpoch));
        const uint64_t versions = textureVersions(s);
        mix(&versions, sizeof(versions));
        if (frameLightAddress && f.lights.mapped)
        {
            // The header's buffer addresses change with the frame in flight; what they point at is what counts.
            GpuFrame header;
            std::memcpy(&header, f.lights.mapped, sizeof(header));
            header.atmosphere = header.aerial = header.volumes = header.volumeParams = 0;
            mix(&header, sizeof(header));
            mix(static_cast<const GpuLight*>(f.lights.mapped) + 1, sizeof(GpuLight) * size_t(frameLightCount));
            if (frameAtmosphereAddress && f.atmosphere.mapped)
                mix(f.atmosphere.mapped, sizeof(GpuAtmosphere));
            if (frameVolumeParams && f.volumeParams.mapped)
                mix(f.volumeParams.mapped, sizeof(GpuVolume) * frameVolumeCount);
        }
        in.signature = sig;

        if (!v.pathTrace)
            v.pathTrace = PathTracer::makeView();
        std::vector<compute::Buffer> garbage;
        PathTracer::Result result;
        const bool ok = pathTracer.record(vk, cmd, *v.pathTrace, in, garbage, result);
        for (compute::Buffer& b : garbage)
            f.staging.push_back({b.buffer, b.alloc});
        if (!ok || !result.color)
            return false;
        more = !result.converged;
        v.timing.pathSamples = result.samples;

        s.pathTraceHandOver = FrameState::HandedOver{s.meshes, s.envBackground, s.ambientOcclusion, s.kuwahara, s.ink.on, s.groundShadow};
        s.externalScene = true;
        s.externalColor = result.color;
        s.externalDepth = result.depth;
        s.externalBottomUp = false;
        s.externalPremultiplied = false;
        s.externalExposure = 1.0f;
        s.externalDepthUnproject.reset();
        handOverScene(s);
        prepareTexture(cmd, f, s.externalColor, "path traced view");
        prepareTexture(cmd, f, s.externalDepth, "path traced depth");
        // The meshes now draw only their wires: batch and record them again, and have the next frame start from scratch.
        writeInstances(f, s, nullptr, false);
        v.keptRecordsValid = false;
        prepareRecords(v, s, false);
        v.keptRecordsValid = false;
        // An empty scene next frame would match the cleared list and reuse batches pointing at this frame's draws.
        v.keptMeshes = {};
        v.keptBatches = {};
        return true;
    }

    /** The extended shading channels of a material into a path tracer section. */
    void extendedSection(const Material& m, PtSection& ps)
    {
        if (m.style.model != ShadingModel::Extended)
            return;
        const ExtendedShading& e = m.ext;
        ps.ext0 = glm::vec4(e.sheenColor, e.sheenRoughness);
        ps.ext1 = glm::vec4(e.coat, e.coatRoughness, e.anisotropy, e.anisotropyRotation);
        ps.ext2 = glm::vec4(e.subsurfaceColor, e.transmission);
        ps.ext3 = glm::vec4(e.specularColor * e.specularWeight, e.ior);
        const std::array<uint32_t, kExtendedMaps> h = extendedHandles(m);
        uint32_t words[8];
        std::fill(std::begin(words), std::end(words), 0xffffffffu);
        for (uint32_t k = 0; k < kExtendedMaps; ++k)
        {
            const uint32_t shift = (k & 1) * 16;
            words[k / 2] = (words[k / 2] & ~(0xffffu << shift)) | (h[k] << shift);
        }
        ps.extMaps0 = glm::uvec4(words[0], words[1], words[2], words[3]);
        ps.extMaps1 = glm::uvec4(words[4], words[5], words[6], words[7]);
        ps.subsurfaceRadius = e.subsurfaceRadius;
    }

    // ---------------------------------------------------------------- displacement preview

    /** A displaced mesh's undisplaced vertices, its directions, and what it was last displaced with. */
    struct DisplaceState
    {
        compute::Buffer base, dirs;
        uint64_t signature = 0;
    };
    std::unordered_map<uint64_t, DisplaceState> displaceStates; // by RenderMesh key
    /** Height images' texels copied into buffers for the displacement kernel, by GpuImage key. */
    struct HeightTexels
    {
        compute::Buffer texels;
        uint64_t version = 0;
        uint64_t lastUsed = 0;
    };
    std::unordered_map<uint64_t, HeightTexels> heightTexels;
    displacement::Kernel displaceKernel;
    bool displaceUnavailable = false;

    void dropDisplacement(uint64_t meshKey)
    {
        auto it = displaceStates.find(meshKey);
        if (it == displaceStates.end())
            return;
        compute::destroy(vk, it->second.base);
        compute::destroy(vk, it->second.dirs);
        displaceStates.erase(it);
    }

    /** The GPU images a height map samples, with the UDIM tile each covers ({-1, -1} for a plain map). */
    static std::vector<std::pair<std::shared_ptr<GpuImage>, glm::ivec2>> heightImages(const TexturePtr& t)
    {
        std::vector<std::pair<std::shared_ptr<GpuImage>, glm::ivec2>> out;
        if (!t)
            return out;
        if (t->isUdimSet())
        {
            for (const UdimTile& tile : t->tiles)
                if (tile.image && tile.image->gpu)
                    out.push_back({tile.image->gpu, glm::ivec2((tile.udim - 1001) % 10, (tile.udim - 1001) / 10)});
        }
        else if (t->gpu)
            out.push_back({t->gpu, glm::ivec2(-1)});
        return out;
    }

    static const Material* displacedMaterial(const MeshDraw& d, size_t section)
    {
        const uint32_t slot = d.mesh->sections.empty() ? 0 : d.mesh->sections[section].material;
        const Material* m = slot < d.materials.size() ? &d.materials[slot] : nullptr;
        return m && m->heightMap && m->displacementDepth != 0.0f ? m : nullptr;
    }

    /**
     * Moves the vertices of displaced draws (tessellated meshes whose materials carry a height map) whenever their height
     * images or settings change: the undisplaced copy back into the vertex buffer, then the kernel per section and tile.
     */
    void prepareDisplacement(VkCommandBuffer cmd, Frame& f, const FrameState& s)
    {
        auto displaced = [](const MeshDraw& d) { return d.mesh && !d.mesh->displaceDirs.empty() && !d.mesh->dynamic && !d.mesh->shareVertices; };
        if (displaceUnavailable || std::ranges::none_of(s.meshes, displaced))
            return;
        LILA_ZONE();
        if (!displaceKernel.valid() && !displaceKernel.init(vk))
        {
            displaceUnavailable = true;
            log::warn("render: the displacement kernel is unavailable, so displaced meshes draw undisplaced");
            return;
        }
        bool wrote = false;
        std::unordered_set<uint64_t> done;
        for (const MeshDraw& d : s.meshes)
        {
            if (!displaced(d) || !done.insert(d.mesh->key).second)
                continue;
            const RenderMesh& mesh = *d.mesh;
            GpuMesh* g = gpuMesh(d.mesh);
            if (!g || !g->vertices.buffer || mesh.vertices.size() != mesh.displaceDirs.size())
                continue;
            const size_t sections = std::min(mesh.displaceRanges.size(), mesh.sections.empty() ? size_t(1) : mesh.sections.size());
            // What the displacement depends on: each section's height images and their versions, depth, mid and uv set.
            uint64_t sig = 1469598103934665603ull;
            auto mix = [&](uint64_t x) { sig = (sig ^ x) * 1099511628211ull; };
            for (size_t si = 0; si < sections; ++si)
            {
                const Material* mat = displacedMaterial(d, si);
                if (!mat)
                {
                    mix(0);
                    continue;
                }
                for (const auto& [img, tile] : heightImages(mat->heightMap))
                {
                    mix(img->key());
                    mix(img->version());
                }
                uint32_t bits[2];
                std::memcpy(&bits[0], &mat->displacementDepth, 4);
                std::memcpy(&bits[1], &mat->displacementMid, 4);
                mix(bits[0] | uint64_t(bits[1]) << 32);
                mix(mat->flags & MatUv1);
            }
            auto [it, added] = displaceStates.try_emplace(mesh.key);
            DisplaceState& st = it->second;
            if (!added && st.signature == sig)
                continue;
            const VkDeviceSize bytes = mesh.vertices.size() * sizeof(MeshVertex);
            const VkDeviceSize dirBytes = mesh.displaceDirs.size() * sizeof(glm::vec4);
            if (!st.base.buffer)
                try
                {
                    st.base = compute::makeBuffer(vk, bytes, 0, compute::Host::None);
                    st.dirs = compute::makeBuffer(vk, dirBytes, 0, compute::Host::None);
                    AllocatedBuffer dirStaging = createBuffer(mesh.displaceDirs.data(), dirBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
                    AllocatedBuffer baseStaging = createBuffer(mesh.vertices.data(), bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
                    f.staging.push_back(dirStaging);
                    f.staging.push_back(baseStaging);
                    const VkBufferCopy dirRegion{0, 0, dirBytes}, baseRegion{0, 0, bytes};
                    vkCmdCopyBuffer(cmd, dirStaging.buffer, st.dirs.buffer, 1, &dirRegion);
                    vkCmdCopyBuffer(cmd, baseStaging.buffer, st.base.buffer, 1, &baseRegion);
                }
                catch (const std::exception& e)
                {
                    log::error("render: {}", e.what());
                    dropDisplacement(mesh.key);
                    continue;
                }
            st.signature = sig;
            if (!wrote)
                // Earlier frames may still draw or trace these vertices.
                memoryBarrier(cmd, VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
            wrote = true;
            for (size_t si = 0; si < sections; ++si)
                if (const Material* mat = displacedMaterial(d, si))
                    for (const auto& [img, tile] : heightImages(mat->heightMap))
                        copyHeightTexels(cmd, f, *img);
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT);
            const VkBufferCopy whole{0, 0, bytes};
            vkCmdCopyBuffer(cmd, st.base.buffer, g->vertices.buffer, 1, &whole);
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
            const VkDeviceAddress vertexAddress = bufferAddress(g->vertices.buffer);
            for (size_t si = 0; si < sections; ++si)
            {
                const Material* mat = displacedMaterial(d, si);
                if (!mat)
                    continue;
                for (const auto& [img, tile] : heightImages(mat->heightMap))
                {
                    auto h = heightTexels.find(img->key());
                    if (h == heightTexels.end() || !h->second.texels.buffer)
                        continue;
                    displacement::Push p;
                    p.vertices = vertexAddress;
                    p.base = st.base.address;
                    p.dirs = st.dirs.address;
                    p.height = h->second.texels.address;
                    p.firstVertex = mesh.displaceRanges[si].x;
                    p.count = mesh.displaceRanges[si].y;
                    p.width = uint32_t(img->width());
                    p.heightPx = uint32_t(img->height());
                    p.format = uint32_t(img->format());
                    p.uv1 = (mat->flags & MatUv1) ? 1u : 0u;
                    p.tileU = tile.x;
                    p.tileV = tile.y;
                    p.depth = mat->displacementDepth;
                    p.mid = mat->displacementMid;
                    displacement::record(cmd, displaceKernel, p);
                }
            }
            g->blasStale = g->blas != VK_NULL_HANDLE;
        }
        if (wrote)
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                          VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);
        evictHeightTexels();
    }

    /** img's texels into its buffer for the kernel, when they changed since the last copy. */
    void copyHeightTexels(VkCommandBuffer cmd, Frame& f, GpuImage& img)
    {
        std::vector<compute::Buffer> staging;
        const bool ready = img.prepare(vk, cmd, staging);
        for (compute::Buffer& b : staging)
            f.staging.push_back({b.buffer, b.alloc});
        if (!ready)
            return;
        HeightTexels& h = heightTexels[img.key()];
        h.lastUsed = frameCounter;
        const VkDeviceSize need = VkDeviceSize(img.width()) * VkDeviceSize(img.height()) * VkDeviceSize(texelBytes(img.format()));
        if (h.texels.size < need)
        {
            compute::destroy(vk, h.texels);
            try
            {
                h.texels = compute::makeBuffer(vk, need, 0, compute::Host::None);
            }
            catch (const std::exception& e)
            {
                log::error("render: {}", e.what());
                return;
            }
            h.version = 0;
        }
        if (h.version != img.version())
        {
            img.recordRead(cmd, h.texels);
            h.version = img.version();
        }
    }

    void evictHeightTexels()
    {
        if (frameCounter % 240 != 0)
            return;
        std::vector<uint64_t> stale;
        for (auto& [key, h] : heightTexels)
            if (h.lastUsed + 480 < frameCounter)
                stale.push_back(key);
        if (stale.empty())
            return;
        vkDeviceWaitIdle(vk.device);
        for (uint64_t key : stale)
        {
            compute::destroy(vk, heightTexels[key].texels);
            heightTexels.erase(key);
        }
    }

    // ---------------------------------------------------------------- heightfield draw path

    /**
     * Uploads the heightfields' grids and picks their patches for this view and the frame's shadow tiles
     * (HeightfieldRenderer). After writeLights, before rendering begins.
     */
    void prepareHeightfields(VkCommandBuffer cmd, Frame& f, const FrameState& s, uint32_t heightPx)
    {
        heightfields.bindless = bindless;
        std::vector<glm::mat4> shadowViews;
        if (heightfields.shadow)
            for (const ShadowView& v : frameShadows)
                shadowViews.push_back(v.viewProj);
        heightfields.prepare(vk, cmd, &f, s, heightPx, frameCounter,
                             [&](const TexturePtr& t, bool normal) { return mapHandle(t, normal ? kFlatNormalKey : kWhiteSrgbKey); }, shadowViews);
    }

    /** A heightfield's material as the mesh shader takes it, and the set its maps sample through (null draws nothing). */
    MeshPush heightfieldPush(const FrameState& s, const HeightfieldDraw& d, VkDescriptorSet& set)
    {
        MeshDraw md;
        md.materials = d.materials;
        md.baseColor = d.color;
        md.roughness = d.roughness;
        md.lightingChannels = d.lightingChannels;
        md.flags = d.flags;
        const DrawBatch b{&md, 0, 0, 1};
        const GpuMesh none{};
        MeshPush p = sectionPush(s, b, none, MeshSection{}, set);
        if (frameTableAddress)
            if (auto it = frameStyles.find({&d, 0u}); it != frameStyles.end())
                p.style = it->second;
        return p;
    }

    enum class HeightfieldPass
    {
        Scene,
        Prepass,
        Shadow,
        Depth, // recordSteadyDepth
    };

    /**
     * The prepared heightfields, opaque and depth tested like meshes: shaded (or wire alone), into the AO prepass, into
     * shadow tile shadowView's depth, or into the steady depth.
     */
    void drawHeightfields(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj, VkDescriptorSet aoSet,
                          HeightfieldPass pass = HeightfieldPass::Scene, int shadowView = -1)
    {
        if (heightfields.count() == 0)
            return;
        LILA_ZONE();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 2, 1, &aoSet, 0, nullptr);
        VkPipeline bound = VK_NULL_HANDLE;
        VkDescriptorSet boundSet = VK_NULL_HANDLE;
        for (size_t i = 0; i < heightfields.count(); ++i)
        {
            const HeightfieldDraw& d = heightfields.draw(i);
            const bool shaded = (d.flags & DrawShaded) != 0;
            const VkPipeline want = pass == HeightfieldPass::Prepass ? (shaded ? heightfields.prepass : VK_NULL_HANDLE)
                                    : pass == HeightfieldPass::Depth  ? (shaded ? heightfieldDepthPipeline : VK_NULL_HANDLE)
                                    : pass == HeightfieldPass::Shadow ? (shaded && !(d.flags & DrawNoCast) ? heightfields.shadow : VK_NULL_HANDLE)
                                    : shaded                          ? heightfields.shaded
                                                                      : heightfields.wire;
            VkDescriptorSet set = VK_NULL_HANDLE;
            const MeshPush p = heightfieldPush(s, d, set);
            if (!want || !set)
                continue;
            if (want != bound)
            {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = want);
                vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
            }
            if (set != boundSet)
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 1, 1, &(boundSet = set), 0, nullptr);
            heightfields.record(cmd, meshLayout, i, p, viewProj, pass == HeightfieldPass::Shadow ? shadowView : -1);
        }
        // The meshes after these set their own cull mode again.
        cullCmd = VK_NULL_HANDLE;
    }

    /** Copies the vertices edited since the last frame into the GPU copies of dynamic meshes. Runs before rendering begins. */
    /** The mesh holding the live vertices d draws from: its own, or the one it shares vertices with. Null when static. */
    static const std::shared_ptr<const RenderMesh>* liveSource(const MeshDraw& d)
    {
        if (!d.mesh)
            return nullptr;
        if (d.mesh->dynamic)
            return &d.mesh;
        return d.mesh->shareVertices && d.mesh->shareVertices->dynamic ? &d.mesh->shareVertices : nullptr;
    }

    /** dynamic, when given, lists the indices of the draws with dynamic meshes, so the rest needn't be looked at. */
    void prepareDynamicMeshes(VkCommandBuffer cmd, Frame& f, const FrameState& s, const std::vector<uint32_t>* dynamic = nullptr)
    {
        LILA_ZONE();

        std::vector<VkBufferCopy> regions;
        std::vector<MeshVertex> data;
        bool first = true;
        const size_t count = dynamic ? dynamic->size() : s.meshes.size();
        for (size_t k = 0; k < count; ++k)
        {
            const std::shared_ptr<const RenderMesh>* live = liveSource(s.meshes[dynamic ? (*dynamic)[k] : k]);
            if (!live)
                continue;
            const std::shared_ptr<const RenderMesh>& mesh = *live;
            auto it = meshCache.find(mesh->key);
            if (it == meshCache.end())
            {
                gpuMesh(mesh);
                continue;
            }
            DynamicVertices& dv = *mesh->dynamic;
            if (!dv.pending.exchange(false, std::memory_order_acquire) && it->second.keep == mesh)
                continue;
            regions.clear();
            data.clear();
            {
                std::scoped_lock lock(dv.mutex);
                if (dv.allDirty)
                {
                    data = dv.vertices;
                    regions.push_back({0, 0, data.size() * sizeof(MeshVertex)});
                }
                else if (!dv.dirty.empty())
                {
                    std::sort(dv.dirty.begin(), dv.dirty.end());
                    dv.dirty.erase(std::unique(dv.dirty.begin(), dv.dirty.end()), dv.dirty.end());
                    // Short gaps are cheaper to copy than to split into separate regions.
                    for (size_t i = 0; i < dv.dirty.size();)
                    {
                        size_t j = i + 1;
                        while (j < dv.dirty.size() && dv.dirty[j] - dv.dirty[j - 1] <= 16)
                            ++j;
                        uint32_t begin = dv.dirty[i], end = std::min<uint32_t>(dv.dirty[j - 1] + 1, uint32_t(dv.vertices.size()));
                        if (begin < end)
                        {
                            regions.push_back({data.size() * sizeof(MeshVertex), begin * sizeof(MeshVertex), (end - begin) * sizeof(MeshVertex)});
                            data.insert(data.end(), dv.vertices.begin() + begin, dv.vertices.begin() + end);
                        }
                        i = j;
                    }
                }
                dv.dirty.clear();
                dv.allDirty = false;
            }
            // Every snapshot of a live mesh shares one key, so the wire's points come from whichever copy was uploaded first.
            GpuMesh& g = it->second;
            const bool edgesStale = g.keep != mesh && !mesh->edgePoints.empty() && mesh->edgePoints.size() == g.edgePointCount;
            if (g.keep != mesh)
                g.keep = mesh;
            if (regions.empty() && !edgesStale)
                continue;
            if (first)
            {
                // Earlier frames may still read these vertices.
                memoryBarrier(cmd, VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
                              VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                first = false;
            }
            if (!regions.empty())
            {
                AllocatedBuffer staging = createBuffer(data.data(), data.size() * sizeof(MeshVertex), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
                f.staging.push_back(staging);
                vkCmdCopyBuffer(cmd, staging.buffer, g.vertices.buffer, uint32_t(regions.size()), regions.data());
                g.blasStale = g.blas != VK_NULL_HANDLE;
            }
            if (edgesStale)
            {
                const size_t bytes = mesh->edgePoints.size() * sizeof(glm::vec3);
                AllocatedBuffer staging = createBuffer(mesh->edgePoints.data(), bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
                f.staging.push_back(staging);
                const VkBufferCopy region{0, 0, bytes};
                vkCmdCopyBuffer(cmd, staging.buffer, g.edges.buffer, 1, &region);
            }
        }
        if (!first)
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT,
                          VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
    }

    static void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage,
                              VkAccessFlags2 dstAccess)
    {
        VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = srcStage;
        b.srcAccessMask = srcAccess;
        b.dstStageMask = dstStage;
        b.dstAccessMask = dstAccess;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
    }

    /** Descriptor set binding a material's maps, made on first use and kept while frames use it. */
    VkDescriptorSet materialSet(const Material* m)
    {
        std::array<uint64_t, kMaterialBindings> keys = {kWhiteSrgbKey, kFlatNormalKey, kWhiteLinearKey, kWhiteSrgbKey, kWhiteLinearKey};
        if (m)
            keys = {textureKey(m->baseColorMap, kWhiteSrgbKey), textureKey(m->normalMap, kFlatNormalKey), textureKey(m->ormMap, kWhiteLinearKey),
                    textureKey(m->emissiveMap, kWhiteSrgbKey), textureKey(m->style.strokeMap, kWhiteLinearKey)};
        auto it = materialSets.find(keys);
        if (it == materialSets.end())
        {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = materialPool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &materialSetLayout;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (vkAllocateDescriptorSets(vk.device, &ai, &set) != VK_SUCCESS)
            {
                if (!warnedPool)
                    log::warn("render: out of material descriptor sets, so some materials draw without textures");
                warnedPool = true;
                std::array<uint64_t, kMaterialBindings> fallback = {kWhiteSrgbKey, kFlatNormalKey, kWhiteLinearKey, kWhiteSrgbKey, kWhiteLinearKey};
                auto fb = materialSets.find(fallback);
                return fb != materialSets.end() ? fb->second.set : VK_NULL_HANDLE;
            }
            VkDescriptorImageInfo info[kMaterialBindings];
            VkWriteDescriptorSet w[kMaterialBindings]{};
            for (uint32_t i = 0; i < kMaterialBindings; ++i)
            {
                info[i] = {materialSampler, textures[keys[i]].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w[i].dstSet = set;
                w[i].dstBinding = i;
                w[i].descriptorCount = 1;
                w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w[i].pImageInfo = &info[i];
            }
            vkUpdateDescriptorSets(vk.device, kMaterialBindings, w, 0, nullptr);
            it = materialSets.emplace(keys, MaterialSet{set, 0}).first;
        }
        it->second.lastUsed = frameCounter;
        return it->second.set;
    }

    /** Drops textures and sets no frame has used for a while. */
    void evictTextures()
    {
        if (frameCounter % 120 != 60)
            return;
        auto stale = [&](uint64_t last) { return last + 240 < frameCounter; };
        std::vector<uint64_t> deadTextures;
        for (auto& [key, t] : textures)
            if (key < kFlatNormalKey && stale(t.lastUsed))
                deadTextures.push_back(key);
        // Kept records bind their sets without looking them up again, so lastUsed alone can't tell they are in use.
        std::unordered_set<VkDescriptorSet> recorded;
        for (auto& [id, v] : viewports)
            if (v->keptRecordsValid)
                for (const SectionRecord& r : v->keptRecords)
                    recorded.insert(r.set);
        std::vector<std::array<uint64_t, kMaterialBindings>> deadSets;
        for (auto& [keys, set] : materialSets)
            if ((stale(set.lastUsed) && !recorded.contains(set.set)) || std::ranges::any_of(keys, [&](uint64_t k) { return std::ranges::find(deadTextures, k) != deadTextures.end(); }))
                deadSets.push_back(keys);
        std::erase_if(streamed, [&](const auto& e) { return e.second.requested < 0 && !textures.contains(e.first) && stale(e.second.wantedFrame); });
        if (deadTextures.empty() && deadSets.empty())
            return;
        vkDeviceWaitIdle(vk.device);
        for (const auto& keys : deadSets)
        {
            vkFreeDescriptorSets(vk.device, materialPool, 1, &materialSets[keys].set);
            materialSets.erase(keys);
        }
        for (uint64_t key : deadTextures)
        {
            GpuTexture& t = textures[key];
            destroyImage(t.image);
            if (t.slot != kNoSlot)
                freeSlots.push_back(t.slot);
            textures.erase(key);
            if (auto it = streamed.find(key); it != streamed.end() && it->second.requested < 0)
                streamed.erase(it);
        }
    }

    void freeStaging(Frame& f)
    {
        for (AllocatedBuffer& b : f.staging)
            destroyBuffer(b);
        f.staging.clear();
        for (Image& img : f.retiredImages)
            destroyImage(img);
        f.retiredImages.clear();
        freeSlots.insert(freeSlots.end(), f.retiredSlots.begin(), f.retiredSlots.end());
        f.retiredSlots.clear();
        if (!f.retiredSets.empty())
            vkFreeDescriptorSets(vk.device, materialPool, uint32_t(f.retiredSets.size()), f.retiredSets.data());
        f.retiredSets.clear();
        for (compute::Buffer& b : f.scratch)
            compute::destroy(vk, b);
        f.scratch.clear();
    }

    /** Frees the staging of frames the GPU has finished; true while some frame still holds staging. */
    bool reclaimStaging()
    {
        bool held = false;
        for (auto& [id, v] : viewports)
            for (Frame& f : v->frames)
                if (!f.staging.empty() || !f.retiredImages.empty() || !f.retiredSlots.empty() || !f.retiredSets.empty())
                {
                    if (vkGetFenceStatus(vk.device, f.fence) == VK_SUCCESS)
                        freeStaging(f);
                    else
                        held = true;
                }
        return held;
    }

    // ---------------------------------------------------------------- ambient occlusion

    VkDescriptorSet allocateSet(VkDescriptorPool pool, VkDescriptorSetLayout layout)
    {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(vk.device, &ai, &set) != VK_SUCCESS)
            log::error("render: out of ambient occlusion descriptor sets");
        return set;
    }

    void writeImage(VkDescriptorSet set, uint32_t binding, VkDescriptorType type, VkImageView view, VkImageLayout layout,
                    VkSampler sampler = VK_NULL_HANDLE)
    {
        if (!set)
            return;
        VkDescriptorImageInfo ii{type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? VK_NULL_HANDLE : sampler ? sampler : pointSampler, view, layout};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = binding;
        w.descriptorCount = 1;
        w.descriptorType = type;
        w.pImageInfo = &ii;
        vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
    }

    void initAo()
    {
        LILA_ZONE();

        VkDescriptorSetLayoutBinding sb[6];
        for (uint32_t i = 0; i < 6; ++i)
            sb[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.bindingCount = 6;
        lci.pBindings = sb;
        vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &aoSampleLayout);

        VkDescriptorSetLayoutBinding cb[4];
        for (uint32_t i = 0; i < 4; ++i)
            cb[i] = {i, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        lci.bindingCount = 4;
        lci.pBindings = cb;
        vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &aoComputeLayout);

        VkDescriptorSetLayoutBinding composeBindings[8];
        for (uint32_t i = 0; i < 8; ++i)
            composeBindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        lci.bindingCount = 8;
        lci.pBindings = composeBindings;
        vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &composeSetLayout);
        lci.bindingCount = 4;
        lci.pBindings = cb;
        for (uint32_t i = 0; i < 4; ++i)
            cb[i] = {i, i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &postComputeLayout);

        if (vk.rayQuery)
        {
            VkDescriptorSetLayoutBinding rb[4] = {
                {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            };
            lci.bindingCount = 4;
            lci.pBindings = rb;
            vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &rtaoSetLayout);
        }

        VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxAoSets * 8}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kMaxAoSets * 2},
                                         {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 64}};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pci.maxSets = kMaxAoSets;
        pci.poolSizeCount = vk.rayQuery ? 3 : 2;
        pci.pPoolSizes = sizes;
        vkCreateDescriptorPool(vk.device, &pci, nullptr, &aoPool);

        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk.physical, kSceneFormat, &fp);
        constexpr VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        sceneFormat = (fp.optimalTilingFeatures & need) == need ? kSceneFormat : kSceneFallbackFormat;

        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = VK_FILTER_NEAREST;
        sci.minFilter = VK_FILTER_NEAREST;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(vk.device, &sci, nullptr, &pointSampler);

        float one = 1.0f;
        whiteAo = createTexture(kAoFormat, {1, 1}, 1, false);
        uploadImage(whiteAo.image, {1, 1}, 1, 1, sizeof(float), {&one});
        whiteAoSet = allocateSet(aoPool, aoSampleLayout);
        for (uint32_t b = 0; b < 3; ++b)
            writeImage(whiteAoSet, b, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, whiteAo.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        const uint16_t zero[4] = {0, 0, 0, 0};
        blackBevel = createTexture(VK_FORMAT_R16G16B16A16_SFLOAT, {1, 1}, 1, false);
        uploadImage(blackBevel.image, {1, 1}, 1, 1, sizeof(zero), {zero});
        writeImage(whiteAoSet, 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, blackBevel.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        writeImage(whiteAoSet, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, whiteAo.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        writeImage(whiteAoSet, 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, blackBevel.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        initReflections();
        initFlares();
        initFilm();
        initAtmosphere();
        initVolumes();
    }

    void destroyAo()
    {
        destroyFilm();
        destroyAtmosphere();
        destroyVolumes();
        destroyFlares();
        destroyReflections();
        destroyImage(whiteAo);
        if (pointSampler)
            vkDestroySampler(vk.device, pointSampler, nullptr);
        if (aoPool)
            vkDestroyDescriptorPool(vk.device, aoPool, nullptr);
        for (Image* img : {&identityLut, &blackBevel})
            destroyImage(*img);
        for (auto& [key, img] : luts)
            destroyImage(img);
        luts.clear();
        for (VkDescriptorSetLayout* l : {&aoSampleLayout, &aoComputeLayout, &composeSetLayout, &postComputeLayout, &rtaoSetLayout})
            if (*l)
            {
                vkDestroyDescriptorSetLayout(vk.device, *l, nullptr);
                *l = VK_NULL_HANDLE;
            }
        pointSampler = VK_NULL_HANDLE;
        aoPool = VK_NULL_HANDLE;
    }

    /** Sized with the swapchain. The two AO images stay in GENERAL so compute can write and shaders can sample them. */
    void createAoImages(Viewport& v, VkExtent2D extent)
    {
        LILA_ZONE();

        constexpr auto sampled = VK_IMAGE_USAGE_SAMPLED_BIT;
        v.aoDepth = createImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_ASPECT_DEPTH_BIT);
        v.aoNormal = createImage(kAoNormalFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT,
                                 VK_IMAGE_ASPECT_COLOR_BIT);
        v.aoRaw = createImage(kAoFormat, VK_IMAGE_USAGE_STORAGE_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.aoFinal = createImage(kAoFormat, VK_IMAGE_USAGE_STORAGE_BIT | sampled | VK_IMAGE_USAGE_TRANSFER_DST_BIT, extent, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT);

        constexpr auto sampler = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        constexpr auto depthRead = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        constexpr auto shaderRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        for (VkDescriptorSet set : {v.gtaoSet, v.denoiseSet})
        {
            writeImage(set, 0, sampler, v.aoDepth.view, depthRead);
            writeImage(set, 1, sampler, v.aoNormal.view, shaderRead);
        }
        writeImage(v.gtaoSet, 2, sampler, v.aoFinal.view, general);
        writeImage(v.gtaoSet, 3, storage, v.aoRaw.view, general);
        writeImage(v.denoiseSet, 2, sampler, v.aoRaw.view, general);
        writeImage(v.denoiseSet, 3, storage, v.aoFinal.view, general);
        writeImage(v.rtaoSet, 0, sampler, v.aoDepth.view, depthRead);
        writeImage(v.rtaoSet, 1, sampler, v.aoNormal.view, shaderRead);
        writeImage(v.rtaoSet, 3, storage, v.aoRaw.view, general);
        v.bevel = createImage(VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        writeImage(v.bevelSet, 0, sampler, v.aoDepth.view, depthRead);
        writeImage(v.bevelSet, 1, sampler, v.aoNormal.view, shaderRead);
        writeImage(v.bevelSet, 3, storage, v.bevel.view, general);
        writeImage(v.aoSampleSet, 3, sampler, v.bevel.view, general);
        v.rtShadow = createImage(VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT,
                                 VK_IMAGE_ASPECT_COLOR_BIT);
        writeImage(v.shadowSet, 0, sampler, v.aoDepth.view, depthRead);
        writeImage(v.shadowSet, 1, sampler, v.aoNormal.view, shaderRead);
        writeImage(v.shadowSet, 3, storage, v.rtShadow.view, general);
        writeImage(v.aoSampleSet, 4, sampler, v.rtShadow.view, general);
        writeImage(v.aoSampleSet, 0, sampler, v.aoFinal.view, general);
        writeImage(v.aoSampleSet, 1, sampler, v.aoDepth.view, depthRead);
        writeImage(v.aoSampleSet, 2, sampler, v.aoNormal.view, shaderRead);
        writeImage(v.volumeSet, 0, sampler, v.aoDepth.view, depthRead);

        v.postColor = createImage(v.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        writeImage(v.postSet, 0, sampler, v.postColor.view, shaderRead);

        v.cloudColor = createImage(sceneFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.cloudDepth = createImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT,
                                   VK_IMAGE_ASPECT_DEPTH_BIT);
        writeImage(v.edlSet, 0, sampler, v.cloudColor.view, shaderRead);
        writeImage(v.edlSet, 1, sampler, v.cloudDepth.view, depthRead);
        writeImage(v.edlSet, 2, sampler, v.aoNormal.view, shaderRead);
    }

    /** The scene target, its resolved depth and the temporal history, with the sets the TAA and compose passes read them through. */
    void createSceneTargets(Viewport& v, VkExtent2D extent)
    {
        LILA_ZONE();

        constexpr auto sampled = VK_IMAGE_USAGE_SAMPLED_BIT;
        const bool msaa = vk.msaa != VK_SAMPLE_COUNT_1_BIT;
        if (msaa)
        {
            v.sceneMs = createImage(sceneFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT, extent, vk.msaa,
                                    VK_IMAGE_ASPECT_COLOR_BIT);
            v.sceneDepth = createImage(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | sampled, extent, VK_SAMPLE_COUNT_1_BIT,
                                       VK_IMAGE_ASPECT_DEPTH_BIT);
        }
        constexpr auto copied = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        v.scene = createImage(sceneFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | sampled | copied, extent, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT);
        for (Image& h : v.history)
            h = createImage(kHistoryFormat, VK_IMAGE_USAGE_STORAGE_BIT | sampled | copied, extent, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.historyValid = false;

        constexpr auto sampler = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto shaderRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        constexpr auto depthRead = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        const VkImageView depthViews[2] = {msaa ? v.sceneDepth.view : v.depth.view, v.aoDepth.view};
        for (int i = 0; i < 2; ++i)
            for (int d = 0; d < 2; ++d)
            {
                VkDescriptorSet set = v.taaSets[i][d];
                writeImage(set, 0, sampler, v.scene.view, shaderRead);
                writeImage(set, 1, sampler, depthViews[d], depthRead);
                writeImage(set, 2, sampler, v.history[1 - i].view, general, linearSampler);
                writeImage(set, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, v.history[i].view, general);
            }
        // The film images first: the post, flare and film sets read film[0] as the fourth compose input.
        for (Image& img : v.film)
            destroyImage(img);
        createFilmTargets(v, extent);
        createPostTargets(v, extent);
        createReflectTargets(v, extent);
        createFlareTargets(v, extent);
    }

    /** A 2D image of `mips` levels with a view of each besides the whole one, for compute passes writing level by level. */
    Image createLevels(VkFormat format, VkImageUsageFlags usage, VkExtent2D extent, uint32_t mips, std::vector<VkImageView>& levels)
    {
        Image img;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = format;
        ici.extent = {extent.width, extent.height, 1};
        ici.mipLevels = mips;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.usage = usage;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(vk.allocator, &ici, &aci, &img.image, &img.alloc, nullptr) != VK_SUCCESS)
            return {};
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = img.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, 1};
        vkCreateImageView(vk.device, &vci, nullptr, &img.view);
        for (uint32_t mip = 0; mip < mips; ++mip)
        {
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1};
            VkImageView view = VK_NULL_HANDLE;
            vkCreateImageView(vk.device, &vci, nullptr, &view);
            levels.push_back(view);
        }
        return img;
    }

    /** Bloom chains, the exposure histogram and state, and the sets the bloom, exposure and compose passes read them through. */
    void createPostTargets(Viewport& v, VkExtent2D extent)
    {
        LILA_ZONE();

        constexpr auto storage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const VkExtent2D half{std::max(extent.width / 2, 1u), std::max(extent.height / 2, 1u)};
        uint32_t levels = 1;
        while (levels < kMaxBloomLevels && std::min(half.width, half.height) >> levels >= 8)
            ++levels;
        v.bloomLevels = levels;
        v.bloomDown = createLevels(kBloomFormat, storage, half, levels, v.bloomDownViews);
        v.bloomUp = createLevels(kBloomFormat, storage, half, levels, v.bloomUpViews);
        v.histogram = createImage(VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, {64, 1}, VK_SAMPLE_COUNT_1_BIT,
                                  VK_IMAGE_ASPECT_COLOR_BIT);
        v.exposureState = createImage(VK_FORMAT_R32_SFLOAT, storage | VK_IMAGE_USAGE_TRANSFER_DST_BIT, {2, 1}, VK_SAMPLE_COUNT_1_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT);
        v.postImagesReady = false;
        v.exposureValid = false;
        v.lutKey = 0;
        v.viewLutKey = 0;
        v.curvesKey = 0;
        v.curves = createImage(VK_FORMAT_R16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               {uint32_t(GradeCurves::kSize), uint32_t(GradeCurves::kRows)}, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        for (VkDescriptorSet set : v.composeSets)
            writeImage(set, 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, v.curves.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, linearSampler);
        if (!v.bloomDown.image || !v.bloomUp.image)
            return;

        constexpr auto sampler = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto storageType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto shaderRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const std::pair<VkImageView, VkImageLayout> inputs[kComposeInputs] = {
            {v.scene.view, shaderRead}, {v.history[0].view, general}, {v.history[1].view, general}, {v.film[0].view, general}};
        for (int i = 0; i < kComposeInputs; ++i)
        {
            writeImage(v.bloomSets[i], 0, sampler, inputs[i].first, inputs[i].second, linearSampler);
            writeImage(v.bloomSets[i], 2, storageType, v.bloomDownViews[0], general);
            writeImage(v.exposureSets[i], 0, sampler, inputs[i].first, inputs[i].second);
            writeImage(v.exposureSets[i], 2, storageType, v.histogram.view, general);
            writeImage(v.exposureSets[i], 3, storageType, v.exposureState.view, general);
            writeImage(v.composeSets[i], 0, sampler, inputs[i].first, inputs[i].second, linearSampler);
            writeImage(v.composeSets[i], 1, sampler, v.bloomUpViews[0], general, linearSampler);
            writeImage(v.composeSets[i], 3, sampler, v.exposureState.view, general);
        }
        for (uint32_t mip = 1; mip < levels; ++mip)
        {
            VkDescriptorSet down = v.bloomSets[kComposeInputs + mip - 1];
            writeImage(down, 0, sampler, v.bloomDownViews[mip - 1], general, linearSampler);
            writeImage(down, 2, storageType, v.bloomDownViews[mip], general);
        }
        // Up level mip blends the level below it (the down chain's last level at the bottom) into the down chain's own level.
        for (uint32_t mip = 0; mip + 1 < levels; ++mip)
        {
            VkDescriptorSet up = v.bloomSets[kComposeInputs + kMaxBloomLevels - 1 + mip];
            writeImage(up, 0, sampler, mip + 2 == levels ? v.bloomDownViews[mip + 1] : v.bloomUpViews[mip + 1], general, linearSampler);
            writeImage(up, 1, sampler, v.bloomDownViews[mip], general, linearSampler);
            writeImage(up, 2, storageType, v.bloomUpViews[mip], general);
        }
    }


    static bool anyShaded(const FrameState& s)
    {
        return std::ranges::any_of(s.meshes, [](const MeshDraw& d) { return (d.flags & DrawShaded) && d.mesh && !d.mesh->indices.empty(); }) ||
               std::ranges::any_of(s.heightfields, [](const HeightfieldDraw& d) { return (d.flags & DrawShaded) != 0; });
    }

    /**
     * Records the depth/normal prepass and both AO dispatches ahead of the main pass, leaving v.aoFinal ready for the
     * mesh shader. The images are shared by both frames in flight, so each first use waits on the previous frame's reads.
     */
    void recordAo(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, const glm::mat4& viewProj, bool gtao = true)
    {
        LILA_ZONE();

        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto colorStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto depthWrite = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;

        barrier(cmd, v.aoDepth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, compute | fragment, 0, depthStage,
                depthWrite, VK_IMAGE_ASPECT_DEPTH_BIT);
        barrier(cmd, v.aoNormal.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, compute | fragment, 0, colorStage,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, color);

        VkRenderingAttachmentInfo normal{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        normal.imageView = v.aoNormal.view;
        normal.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        normal.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        normal.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth.imageView = v.aoDepth.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil = {0.0f, 0};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, v.extent};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &normal;
        ri.pDepthAttachment = &depth;
        // The main pass's section records, so the prepass costs a draw call per section and nothing more.
        if (chunked())
        {
            ChunkPass pass;
            pass.color = kAoNormalFormat;
            pass.extent = v.extent;
            pass.pipeline = prepassPipeline;
            pass.aoSet = whiteAoSet;
            pass.viewProj = viewProj;
            // The heightfields draw inline first, in an instance of the pass that the chunks' instance resumes.
            const bool heightfieldsFirst = heightfields.count() > 0;
            if (heightfieldsFirst)
            {
                ri.flags = VK_RENDERING_SUSPENDING_BIT;
                vkCmdBeginRendering(cmd, &ri);
                const VkViewport viewport{0, 0, float(v.extent.width), float(v.extent.height), 0, 1};
                const VkRect2D scissor{{0, 0}, v.extent};
                vkCmdSetViewport(cmd, 0, 1, &viewport);
                vkCmdSetScissor(cmd, 0, 1, &scissor);
                drawHeightfields(cmd, s, viewProj, whiteAoSet, HeightfieldPass::Prepass);
                vkCmdEndRendering(cmd);
                pass.flags = VK_RENDERING_RESUMING_BIT;
            }
            const std::vector<VkCommandBuffer> chunks = recordChunks(f, s, pass);
            ri.flags = pass.flags | VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
            vkCmdBeginRendering(cmd, &ri);
            vkCmdExecuteCommands(cmd, uint32_t(chunks.size()), chunks.data());
            cullCmd = VK_NULL_HANDLE;
        }
        else
        {
            vkCmdBeginRendering(cmd, &ri);
            VkViewport viewport{0, 0, float(v.extent.width), float(v.extent.height), 0, 1};
            VkRect2D scissor{{0, 0}, v.extent};
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, prepassPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 2, 1, &whiteAoSet, 0, nullptr);
            cullCmd = VK_NULL_HANDLE;
            drawHeightfields(cmd, s, viewProj, whiteAoSet, HeightfieldPass::Prepass);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, prepassPipeline);
            VkDescriptorSet boundSet = VK_NULL_HANDLE;
            for (SectionRecord& r : *frameRecords)
                if (!r.translucent)
                    emitSection(cmd, s, r.push, r.set, *r.mesh, r.section, frameBatches.shaded[r.batch].count, viewProj, boundSet);
        }
        vkCmdEndRendering(cmd);

        barrier(cmd, v.aoDepth.image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depthStage,
                depthWrite, compute | fragment, read, VK_IMAGE_ASPECT_DEPTH_BIT);
        barrier(cmd, v.aoNormal.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, colorStage,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, compute | fragment, read, color);
        if (gtao && !(s.aoRayTraced && recordRtao(cmd, f, v, s, viewProj)))
            recordGtao(cmd, v, s, false);
    }

    /** ink.slang's material slot for a material: 0 for none. */
    static uint32_t inkSlot(const Material* m)
    {
        return m && m->inkKey ? m->inkKey % (kInkMaterialSlots - 1) + 1 : 0;
    }

    static uint32_t packInkColor(const glm::vec4& c)
    {
        const glm::uvec4 u(glm::clamp(c, 0.0f, 1.0f) * 255.0f + 0.5f);
        return u.r | u.g << 8 | u.b << 16 | u.a << 24;
    }

    /** True when the frame draws ink: lines on, sets to draw, the pipelines and shaded meshes to draw them over. */
    bool inkWanted(const FrameState& s) const
    {
        return s.ink.on && !s.ink.sets.empty() && inkIdPipeline && inkEdgePipeline && inkDrawPipeline && prepassPipeline && !s.xray &&
               !s.externalScene && anyShaded(s);
    }

    /** Lazily, as most views never draw ink: the id and edge targets and the set that reads them with the prepass. */
    void ensureInkImages(Viewport& v)
    {
        if (v.inkId.image || !v.inkSet)
            return;
        constexpr auto usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        constexpr auto sampler = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto shaderRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        v.inkId = createImage(kInkIdFormat, usage, v.extent, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.inkEdge = createImage(VK_FORMAT_R32_UINT, usage, v.extent, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        writeImage(v.inkSet, 0, sampler, v.aoDepth.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        writeImage(v.inkSet, 1, sampler, v.aoNormal.view, shaderRead);
        writeImage(v.inkSet, 2, sampler, v.inkId.view, shaderRead);
        writeImage(v.inkSet, 3, sampler, v.inkEdge.view, shaderRead);
    }

    /**
     * Uploads the frame's Line Sets and ink entries into f.ink and fills the push that reads them. The entries follow
     * frameBatches' instances, so this runs after the batches are made.
     */
    void prepareInk(Frame& f, const FrameState& s, const glm::dmat4& sceneViewProj, VkExtent2D extent, InkPush& push)
    {
        LILA_ZONE();

        const InkSettings& ink = s.ink;
        const size_t setCount = std::min(ink.sets.size(), kMaxInkSets);
        const size_t instanceCount = frameBatches.instanceDraw.size();
        const size_t setsBytes = kMaxInkSets * sizeof(InkSetGpu), materialBytes = kInkMaterialSlots * sizeof(InkEntryGpu);
        const size_t bytes = setsBytes + materialBytes + std::max<size_t>(instanceCount, 1) * sizeof(InkEntryGpu);
        if (f.ink.size < bytes)
        {
            compute::destroy(vk, f.ink);
            f.ink = compute::makeBuffer(vk, bytes + bytes / 2, 0, compute::Host::Write);
        }
        auto* sets = static_cast<InkSetGpu*>(f.ink.mapped);
        auto* materials = reinterpret_cast<InkEntryGpu*>(static_cast<char*>(f.ink.mapped) + setsBytes);
        auto* instances = reinterpret_cast<InkEntryGpu*>(static_cast<char*>(f.ink.mapped) + setsBytes + materialBytes);

        float widest = 0.0f;
        for (size_t i = 0; i < setCount; ++i)
        {
            const InkSet& in = ink.sets[i];
            InkSetGpu& g = sets[i];
            g = {};
            g.types = in.types;
            g.creaseCos = std::cos(glm::radians(std::clamp(in.creaseAngle, 0.0f, 180.0f)));
            g.depthStep = std::max(in.depthStep, 1e-4f);
            g.width = std::max(in.width, 0.0f);
            g.innerWidth = std::max(in.innerWidth, 0.0f);
            g.lightWidth = std::clamp(in.lightWidth, 0.0f, 1.0f);
            g.taperDistance = std::max(in.taperDistance, 0.0f);
            g.taperMin = std::clamp(in.taperMin, 0.0f, 1.0f);
            g.color = glm::vec4(in.color, std::clamp(in.opacity, 0.0f, 1.0f));
            g.surface = std::clamp(in.surface, 0.0f, 1.0f);
            g.darken = std::clamp(in.darken, 0.0f, 1.0f);
            g.wobble = std::max(in.wobble, 0.0f);
            g.wobbleScale = std::max(in.wobbleScale, 1.0f);
            g.flags = in.worldWidth ? 1u : 0u;
            g.maxWidth = std::max(in.maxWidth, 0.5f);
            // cm lines reach as far as their cap.
            widest = std::max(widest, (in.worldWidth ? g.maxWidth : g.width) * std::max(1.0f, g.innerWidth) + 2.0f * g.wobble);
        }

        float scale = 1.0f;
        for (InkEntryGpu* e = materials; e != materials + kInkMaterialSlots; ++e)
            *e = {};
        for (const MeshDraw& d : s.meshes)
            for (const Material& mat : d.materials)
                if (const uint32_t slot = inkSlot(&mat))
                {
                    InkEntryGpu& e = materials[slot];
                    e.sets = mat.inkOff ? 0u : ~0u;
                    e.width = std::max(mat.inkWidth, 0.0f);
                    e.color = packInkColor(mat.inkColor);
                    scale = std::max(scale, e.width);
                }
        auto objectOf = [&](uint64_t node) -> const InkObject* {
            auto it = std::ranges::lower_bound(ink.objects, node, {}, &InkObject::node);
            return it != ink.objects.end() && it->node == node ? &*it : nullptr;
        };
        uint64_t lastNode = ~uint64_t(0);
        InkEntryGpu last;
        for (size_t i = 0; i < instanceCount; ++i)
        {
            const uint32_t draw = frameBatches.instanceDraw[i];
            const uint64_t node = draw < s.meshes.size() ? s.meshes[draw].node : 0;
            if (node != lastNode)
            {
                lastNode = node;
                last = {};
                last.sets = ink.defaultSets;
                if (const InkObject* o = node ? objectOf(node) : nullptr)
                {
                    last.sets = o->sets;
                    last.width = std::max(o->width, 0.0f);
                    last.color = packInkColor(o->color);
                    scale = std::max(scale, last.width);
                }
            }
            instances[i] = last;
        }
        vmaFlushAllocation(vk.allocator, f.ink.alloc, 0, VK_WHOLE_SIZE);

        const glm::dmat4 proj = sceneViewProj * glm::inverse(s.view);
        const bool ortho = s.proj[3][3] != 0.0;
        // World-width lines have no size until they meet the depth; past this reach they are clipped.
        const float reach = std::min(std::ceil(widest * scale * 0.5f) + 1.0f, 10.0f);
        push.invProj = glm::mat4(glm::inverse(proj));
        push.size = glm::vec4(float(extent.width), float(extent.height), 1.0f / float(extent.width), 1.0f / float(extent.height));
        push.sets = f.ink.address;
        push.materials = f.ink.address + setsBytes;
        push.instances = f.ink.address + setsBytes + materialBytes;
        push.instanceCount = uint32_t(instanceCount);
        push.setCount = uint32_t(setCount);
        push.light = glm::vec4(inkLightDirection(s), 0.5f * float(extent.height) * std::abs(float(s.proj[1][1])));
        push.params = glm::vec4(reach, ortho ? 1.0f : 0.0f, std::bit_cast<float>(ink.defaultSets), s.gamma);
    }

    /** Toward the frame's first directional light, else the studio key: above the camera and to its left. */
    static glm::vec3 inkLightDirection(const FrameState& s)
    {
        for (const LightDraw& l : s.lights)
            if (l.kind == LightDraw::Directional)
                return -glm::normalize(l.direction);
        const glm::dmat4 eye = glm::inverse(s.view);
        const glm::dvec3 right(eye[0]), up(eye[1]), back(eye[2]);
        return glm::vec3(glm::normalize(back + up * 0.8 - right * 0.6));
    }

    /** The ink id pass over the prepass's depth, then the edge pass, leaving both ready for drawInk. */
    void recordInk(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, const glm::mat4& viewProj, const InkPush& push)
    {
        LILA_ZONE();

        constexpr auto colorStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto colorWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        constexpr auto readOnlyDepth = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

        barrier(cmd, v.inkId.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, fragment, 0, colorStage, colorWrite, color);
        barrier(cmd, v.aoDepth.image, readOnlyDepth, readOnlyDepth, fragment | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, read, depthStage,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkRenderingAttachmentInfo id{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        id.imageView = v.inkId.view;
        id.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        id.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        id.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth.imageView = v.aoDepth.view;
        depth.imageLayout = readOnlyDepth;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, v.extent};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &id;
        ri.pDepthAttachment = &depth;
        const VkViewport viewport{0, 0, float(v.extent.width), float(v.extent.height), 0, 1};
        const VkRect2D scissor{{0, 0}, v.extent};
        if (chunked())
        {
            ChunkPass pass;
            pass.color = kInkIdFormat;
            pass.extent = v.extent;
            pass.pipeline = inkIdPipeline;
            pass.aoSet = whiteAoSet;
            pass.viewProj = viewProj;
            pass.firstChunk = 2 * kMaxChunks;
            const std::vector<VkCommandBuffer> chunks = recordChunks(f, s, pass);
            ri.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
            vkCmdBeginRendering(cmd, &ri);
            vkCmdExecuteCommands(cmd, uint32_t(chunks.size()), chunks.data());
            cullCmd = VK_NULL_HANDLE;
        }
        else
        {
            vkCmdBeginRendering(cmd, &ri);
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, inkIdPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 2, 1, &whiteAoSet, 0, nullptr);
            cullCmd = VK_NULL_HANDLE;
            VkDescriptorSet boundSet = VK_NULL_HANDLE;
            for (SectionRecord& r : *frameRecords)
                if (!r.translucent)
                    emitSection(cmd, s, r.push, r.set, *r.mesh, r.section, frameBatches.shaded[r.batch].count, viewProj, boundSet);
        }
        vkCmdEndRendering(cmd);
        barrier(cmd, v.inkId.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, colorStage, colorWrite, fragment,
                read, color);
        barrier(cmd, v.aoDepth.image, readOnlyDepth, readOnlyDepth, depthStage, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
                fragment | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, read, VK_IMAGE_ASPECT_DEPTH_BIT);

        barrier(cmd, v.inkEdge.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, fragment, 0, colorStage, colorWrite, color);
        VkRenderingAttachmentInfo edge{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        edge.imageView = v.inkEdge.view;
        edge.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        edge.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        edge.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ei = ri;
        ei.flags = 0;
        ei.pColorAttachments = &edge;
        ei.pDepthAttachment = nullptr;
        vkCmdBeginRendering(cmd, &ei);
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, inkEdgePipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, inkLayout, 0, 1, &v.inkSet, 0, nullptr);
        vkCmdPushConstants(cmd, inkLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        barrier(cmd, v.inkEdge.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, colorStage, colorWrite,
                fragment, read, color);
    }

    /** The lines over the scene, inside the scene pass, from what recordInk left. */
    void drawInk(VkCommandBuffer cmd, Viewport& v, const InkPush& push)
    {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, inkDrawPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, inkLayout, 0, 1, &v.inkSet, 0, nullptr);
        vkCmdPushConstants(cmd, inkLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    /** Fast AO: GTAO from the main pass's depth (resolved into aoDepth) with normals taken from it, ready for applyAo. */
    void recordFastAo(VkCommandBuffer cmd, Viewport& v, const FrameState& s)
    {
        LILA_ZONE();

        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        // A depth resolve writes in the colour attachment output stage.
        barrier(cmd, v.aoDepth.image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                depthStage | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, compute, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_IMAGE_ASPECT_DEPTH_BIT);
        barrier(cmd, v.aoNormal.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, compute | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                0, compute, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        recordGtao(cmd, v, s, true);
    }

    /** Multiplies the frame's meshes by the fast AO, in a rendering pass that continues the main one. */
    void applyAo(VkCommandBuffer cmd, Viewport& v)
    {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, aoApplyPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, aoApplyLayout, 0, 1, &v.aoSampleSet, 0, nullptr);
        // Applied to the display-encoded colour as is, which darkens about as much as the accurate mode does.
        const glm::vec4 push(1.0f, 0.0f, 0.0f, 0.0f);
        vkCmdPushConstants(cmd, aoApplyLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    /** GTAO and its blur from aoDepth (and aoNormal unless depthNormals), leaving aoFinal ready for fragment shaders. */
    void recordGtao(VkCommandBuffer cmd, Viewport& v, const FrameState& s, bool depthNormals)
    {
        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        constexpr auto storageWrite = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier(cmd, v.aoRaw.image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute, 0, compute, storageWrite, color);

        glm::dmat4 proj = s.proj;
        AoPush p;
        p.invProj = glm::mat4(glm::inverse(proj));
        p.view = glm::mat4(s.view);
        bool ortho = proj[3][3] == 1.0;
        p.params = glm::vec4(std::max(s.aoRadius, 0.01f), std::max(s.aoIntensity, 0.0f), float(proj[0][0] * 0.5 * v.extent.width),
                             ortho ? 1.0f : 0.0f);
        p.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
        p.options.x = depthNormals ? 1.0f : 0.0f;
        uint32_t gx = (v.extent.width + 7) / 8, gy = (v.extent.height + 7) / 8;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gtaoPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, aoLayout, 0, 1, &v.gtaoSet, 0, nullptr);
        vkCmdPushConstants(cmd, aoLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, gx, gy, 1);

        barrier(cmd, v.aoRaw.image, general, general, compute, storageWrite, compute, read, color);
        recordDenoise(cmd, v, s);
    }

    /** The edge-aware blur from aoRaw into aoFinal, leaving it ready for fragment shaders. */
    void recordDenoise(VkCommandBuffer cmd, Viewport& v, const FrameState& s)
    {
        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        constexpr auto storageWrite = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        glm::dmat4 proj = s.proj;
        AoPush p;
        p.invProj = glm::mat4(glm::inverse(proj));
        p.view = glm::mat4(s.view);
        bool ortho = proj[3][3] == 1.0;
        p.params = glm::vec4(std::max(s.aoRadius, 0.01f), std::max(s.aoIntensity, 0.0f), float(proj[0][0] * 0.5 * v.extent.width),
                             ortho ? 1.0f : 0.0f);
        p.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
        uint32_t gx = (v.extent.width + 7) / 8, gy = (v.extent.height + 7) / 8;
        barrier(cmd, v.aoFinal.image, VK_IMAGE_LAYOUT_UNDEFINED, general, fragment, 0, compute, storageWrite, color);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, denoisePipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, aoLayout, 0, 1, &v.denoiseSet, 0, nullptr);
        vkCmdPushConstants(cmd, aoLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, gx, gy, 1);
        barrier(cmd, v.aoFinal.image, general, general, compute, storageWrite, fragment, read, color);
    }

    // ---------------------------------------------------------------- ray tracing

    VkDeviceAddress bufferAddress(VkBuffer b) const
    {
        VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, b};
        return vkGetBufferDeviceAddress(vk.device, &ai);
    }

    void destroyBlas(GpuMesh& g)
    {
        if (g.blas)
            vkDestroyAccelerationStructureKHR(vk.device, g.blas, nullptr);
        compute::destroy(vk, g.blasBuffer);
        g.blas = VK_NULL_HANDLE;
        g.blasAddress = 0;
    }

    /**
     * The mesh's bottom-level structure, recorded into cmd; its scratch goes with the frame. A live mesh's is built
     * updatable, and with refit an existing one is updated in place from the mesh's current vertices.
     */
    bool buildBlas(VkCommandBuffer cmd, Frame& f, GpuMesh& g, uint32_t vertexCount, bool live, bool refit = false)
    {
        VkAccelerationStructureGeometryKHR geom{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        geom.geometry.triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        geom.geometry.triangles.vertexData.deviceAddress = bufferAddress(g.vertices.buffer);
        geom.geometry.triangles.vertexStride = sizeof(MeshVertex);
        geom.geometry.triangles.maxVertex = std::max(vertexCount, 1u) - 1;
        geom.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
        geom.geometry.triangles.indexData.deviceAddress = bufferAddress(g.indices.buffer);
        VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | (live ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR : 0);
        info.mode = refit ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount = 1;
        info.pGeometries = &geom;
        const uint32_t triangles = g.indexCount / 3;
        VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vkGetAccelerationStructureBuildSizesKHR(vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &triangles, &sizes);
        try
        {
            if (!refit)
                g.blasBuffer = compute::makeBuffer(vk, sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
                                                   compute::Host::None);
            const VkDeviceSize scratch = refit ? sizes.updateScratchSize : sizes.buildScratchSize;
            f.scratch.push_back(compute::makeBuffer(vk, scratch + vk.asScratchAlignment, 0, compute::Host::None));
        }
        catch (const std::exception& e)
        {
            log::error("render: {}", e.what());
            return false;
        }
        if (!refit)
        {
            VkAccelerationStructureCreateInfoKHR aci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
            aci.buffer = g.blasBuffer.buffer;
            aci.size = sizes.accelerationStructureSize;
            aci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            vkCreateAccelerationStructureKHR(vk.device, &aci, nullptr, &g.blas);
        }
        const VkDeviceSize align = vk.asScratchAlignment;
        info.srcAccelerationStructure = refit ? g.blas : VK_NULL_HANDLE;
        info.dstAccelerationStructure = g.blas;
        info.scratchData.deviceAddress = (f.scratch.back().address + align - 1) / align * align;
        const VkAccelerationStructureBuildRangeInfoKHR range{triangles, 0, 0, 0};
        const VkAccelerationStructureBuildRangeInfoKHR* ranges = &range;
        vkCmdBuildAccelerationStructuresKHR(cmd, 1, &info, &ranges);
        VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, g.blas};
        g.blasAddress = vkGetAccelerationStructureDeviceAddressKHR(vk.device, &ai);
        g.blasStale = false;
        return true;
    }

    /**
     * Rebuilds the scene's top-level structure in place from the frame's shaded placements, building bottom-level ones
     * for meshes that have none and refitting those of live meshes whose vertices changed. False when there is nothing
     * to trace or no ray tracing.
     */
    bool buildSceneTlas(VkCommandBuffer cmd, Frame& f)
    {
        if (!vk.rayQuery || (!rtaoPipeline && !bevelPipeline))
            return false;
        // Built once a frame however many passes trace it.
        if (frameTlasBuilt == frameCounter)
            return frameTlasOk;
        frameTlasBuilt = frameCounter;
        frameTlasOk = buildSceneTlasNow(cmd, f);
        return frameTlasOk;
    }

    uint64_t frameTlasBuilt = ~uint64_t(0);
    bool frameTlasOk = false;

    bool buildSceneTlasNow(VkCommandBuffer cmd, Frame& f)
    {
        LILA_ZONE();

        std::vector<VkAccelerationStructureInstanceKHR> instances;
        std::vector<TraceInstance> table;
        frameTlasBatches.clear();
        frameTlasTints.clear();
        std::vector<TraceSection> sections;
        bool built = false;
        for (const DrawBatch& b : frameBatches.shaded)
        {
            const MeshDraw& d = *b.draw;
            if (!d.mesh || d.mesh->indices.empty())
                continue;
            GpuMesh* g = gpuMesh(d.mesh);
            if (!g || g->indexCount < 3)
                continue;
            if (!g->blas || g->blasStale)
            {
                const RenderMesh& source = d.mesh->shareVertices ? *d.mesh->shareVertices : *d.mesh;
                if (g->blas && !built)
                    // The refit reads vertices this frame's upload wrote, over a structure earlier frames' traces read.
                    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                           VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                           VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_SHADER_READ_BIT);
                // Displaced vertices move like a live mesh's, so their structure refits too.
                const bool refittable = liveSource(d) != nullptr || !d.mesh->displaceDirs.empty();
                if (!buildBlas(cmd, f, *g, uint32_t(source.vertices.size()), refittable, g->blas != VK_NULL_HANDLE))
                    continue;
                built = true;
                ++blasEpoch;
            }
            const uint32_t firstSection = uint32_t(sections.size());
            appendTraceSections(d, sections);
            const uint32_t sectionCount = uint32_t(sections.size()) - firstSection;
            for (uint32_t i = 0; i < b.count; ++i)
            {
                frameTlasBatches.push_back(uint32_t(&b - frameBatches.shaded.data()));
                frameTlasTints.push_back(frameBatches.instances[b.first + i].tint);
                const glm::mat4& w = frameBatches.instances[b.first + i].world;
                VkAccelerationStructureInstanceKHR inst{};
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 4; ++c)
                        inst.transform.matrix[r][c] = w[c][r];
                inst.mask = (d.flags & DrawNoCast) ? 0xff & ~kShadowRayMask : 0xff;
                inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
                inst.accelerationStructureReference = g->blasAddress;
                inst.instanceCustomIndex = uint32_t(table.size()) & 0xffffff;
                instances.push_back(inst);
                TraceInstance ti;
                ti.vertices = bufferAddress(g->vertices.buffer);
                ti.indices = bufferAddress(g->indices.buffer);
                for (int r = 0; r < 3; ++r)
                    ti.rows[r] = glm::vec4(w[0][r], w[1][r], w[2][r], w[3][r]);
                ti.sections = firstSection; // an index until the buffer's address is known
                ti.sectionCount = sectionCount;
                ti.tint = glm::packUnorm4x8(glm::clamp(frameBatches.instances[b.first + i].tint, 0.0f, 1.0f));
                table.push_back(ti);
            }
        }
        // An empty structure still traces: the path tracer draws a scene of only volumes against it.
        if (built)
            compute::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                   VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);

        const size_t bytes = std::max<size_t>(instances.size(), 1) * sizeof(VkAccelerationStructureInstanceKHR);
        try
        {
            if (f.tlasInstances.size < bytes)
            {
                compute::destroy(vk, f.tlasInstances);
                f.tlasInstances = compute::makeBuffer(vk, bytes * 2, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                                                      compute::Host::Write);
            }
        }
        catch (const std::exception& e)
        {
            log::error("render: {}", e.what());
            return false;
        }
        if (!instances.empty())
            std::memcpy(f.tlasInstances.mapped, instances.data(), instances.size() * sizeof(VkAccelerationStructureInstanceKHR));
        vmaFlushAllocation(vk.allocator, f.tlasInstances.alloc, 0, VK_WHOLE_SIZE);
        try
        {
            const size_t tableBytes = table.size() * sizeof(TraceInstance);
            const size_t totalBytes = std::max<size_t>(tableBytes + sections.size() * sizeof(TraceSection), sizeof(TraceInstance));
            if (f.traceTable.size < totalBytes)
            {
                compute::destroy(vk, f.traceTable);
                f.traceTable = compute::makeBuffer(vk, totalBytes * 2, 0, compute::Host::Write);
            }
            for (TraceInstance& ti : table)
                ti.sections = f.traceTable.address + tableBytes + ti.sections * sizeof(TraceSection);
            if (tableBytes)
                std::memcpy(f.traceTable.mapped, table.data(), tableBytes);
            if (!sections.empty())
                std::memcpy(static_cast<char*>(f.traceTable.mapped) + tableBytes, sections.data(), sections.size() * sizeof(TraceSection));
            vmaFlushAllocation(vk.allocator, f.traceTable.alloc, 0, VK_WHOLE_SIZE);
            frameTraceTable = f.traceTable.address;
            frameTraceInstances = std::move(table);
        }
        catch (const std::exception& e)
        {
            log::error("render: {}", e.what());
            frameTraceTable = 0;
        }

        VkAccelerationStructureGeometryKHR geom{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        geom.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
        geom.geometry.instances.data.deviceAddress = f.tlasInstances.address;
        VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount = 1;
        info.pGeometries = &geom;
        const uint32_t count = uint32_t(instances.size());
        if (!tlas || count > tlasCapacity)
        {
            // A bigger structure: the sets reading the old one are rewritten before their next use.
            vkDeviceWaitIdle(vk.device);
            if (tlas)
                vkDestroyAccelerationStructureKHR(vk.device, tlas, nullptr);
            compute::destroy(vk, tlasBuffer);
            compute::destroy(vk, tlasScratch);
            tlas = VK_NULL_HANDLE;
            tlasCapacity = std::max(count * 2, 64u);
            VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
            vkGetAccelerationStructureBuildSizesKHR(vk.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &tlasCapacity, &sizes);
            try
            {
                tlasBuffer = compute::makeBuffer(vk, sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
                                                 compute::Host::None);
                tlasScratch = compute::makeBuffer(vk, sizes.buildScratchSize + vk.asScratchAlignment, 0, compute::Host::None);
            }
            catch (const std::exception& e)
            {
                log::error("render: {}", e.what());
                tlasCapacity = 0;
                return false;
            }
            VkAccelerationStructureCreateInfoKHR aci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
            aci.buffer = tlasBuffer.buffer;
            aci.size = sizes.accelerationStructureSize;
            aci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
            vkCreateAccelerationStructureKHR(vk.device, &aci, nullptr, &tlas);
            ++tlasGeneration;
        }
        // The previous frame's traces finish before this rebuild overwrites the structure.
        compute::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                               VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
        const VkDeviceSize align = vk.asScratchAlignment;
        info.dstAccelerationStructure = tlas;
        info.scratchData.deviceAddress = (tlasScratch.address + align - 1) / align * align;
        const VkAccelerationStructureBuildRangeInfoKHR range{count, 0, 0, 0};
        const VkAccelerationStructureBuildRangeInfoKHR* ranges = &range;
        vkCmdBuildAccelerationStructuresKHR(cmd, 1, &info, &ranges);
        compute::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
        return true;
    }

    /** A draw's material sections in triangle order, as reflection hits shade them. */
    static void appendTraceSections(const MeshDraw& d, std::vector<TraceSection>& out)
    {
        auto material = [&](uint32_t slot) {
            TraceSection t;
            if (slot < d.materials.size())
            {
                const Material& m = d.materials[slot];
                t.baseColor = glm::vec4(m.baseColor, m.opacity);
                t.emissive = glm::vec4(m.emissive, 0.0f);
                t.roughness = m.roughness;
                t.metallic = m.metallic;
                t.flags = (m.flags & MatNoInstanceColor ? 0u : kTraceInstanceColor) | (m.flags & MatBaseColorMap ? kTraceBaseColorMap : 0u);
            }
            else
            {
                t.baseColor = glm::vec4(d.baseColor, 1.0f);
                t.roughness = d.roughness;
            }
            return t;
        };
        const RenderMesh& mesh = *d.mesh;
        if (mesh.sections.empty())
        {
            TraceSection t = material(0);
            t.endTriangle = uint32_t(mesh.indices.size() / 3);
            out.push_back(t);
            return;
        }
        const size_t first = out.size();
        for (const MeshSection& sec : mesh.sections)
        {
            TraceSection t = material(sec.material);
            t.endTriangle = (sec.firstIndex + sec.indexCount) / 3;
            out.push_back(t);
        }
        std::sort(out.begin() + first, out.end(), [](const TraceSection& a, const TraceSection& b) { return a.endTriangle < b.endTriangle; });
    }

    static bool anyBevel(const FrameState& s)
    {
        for (const MeshDraw& d : s.meshes)
            if (d.flags & DrawShaded)
                for (const Material& m : d.materials)
                    if (m.bevelRadius > 0.0f)
                        return true;
        return false;
    }

    /** aoFinal as unoccluded, for frames whose traced passes bind the AO set while AO itself is off. */
    void clearAo(VkCommandBuffer cmd, Viewport& v)
    {
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        constexpr auto transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        const VkClearColorValue one{{1.0f, 1.0f, 1.0f, 1.0f}};
        const VkImageSubresourceRange range{color, 0, 1, 0, 1};
        barrier(cmd, v.aoFinal.image, VK_IMAGE_LAYOUT_UNDEFINED, general, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, transfer,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, color);
        vkCmdClearColorImage(cmd, v.aoFinal.image, general, &one, 1, &range);
        barrier(cmd, v.aoFinal.image, general, general, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, color);
    }

    /** Traced visibility from the prepass into v.rtShadow, a channel for each light frameRtLights names. */
    bool recordRtShadow(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, const glm::mat4& viewProj)
    {
        if (!v.shadowSet || frameRtLights.empty() || !buildSceneTlas(cmd, f))
            return false;
        LILA_ZONE();
        if (v.shadowGeneration != tlasGeneration)
        {
            Frame& other = v.frames[(v.frameIndex + 1) % kFramesInFlight];
            vkWaitForFences(vk.device, 1, &other.fence, VK_TRUE, UINT64_MAX);
            VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
            as.accelerationStructureCount = 1;
            as.pAccelerationStructures = &tlas;
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.pNext = &as;
            w.dstSet = v.shadowSet;
            w.dstBinding = 2;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
            v.shadowGeneration = tlasGeneration;
        }
        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier(cmd, v.rtShadow.image, VK_IMAGE_LAYOUT_UNDEFINED, general, fragment, 0, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, color);
        struct
        {
            glm::mat4 invViewProj;
            glm::vec4 position[4];
            glm::vec4 size[4];
            glm::vec4 params;
            glm::vec4 extent;
        } p{};
        p.invViewProj = glm::inverse(viewProj);
        for (size_t c = 0; c < frameRtLights.size(); ++c)
        {
            const LightDraw& l = s.lights[frameRtLights[c] - 1];
            if (l.kind == LightDraw::Directional)
            {
                // The sun's angular radius: its source radius taken as degrees, the real sun's quarter degree by default.
                const float angle = glm::radians(l.radius > 0.0f ? std::min(l.radius, 10.0f) : 0.27f);
                p.position[c] = glm::vec4(-glm::normalize(l.direction), 0.0f);
                p.size[c] = glm::vec4(std::tan(angle), 0.0f, 0.0f, 0.0f);
            }
            else
            {
                p.position[c] = glm::vec4(glm::vec3(l.position), 1.0f);
                p.size[c] = glm::vec4(std::max(l.radius, 0.5f), l.range, 0.0f, 0.0f);
            }
        }
        p.params = glm::vec4(float(frameRtLights.size()), 0.0f, float(frameCounter % 65536), s.accumulateOnly ? 4.0f : 2.0f);
        p.extent = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rtShadowPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rtShadowLayout, 0, 1, &v.shadowSet, 0, nullptr);
        vkCmdPushConstants(cmd, rtShadowLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, (v.extent.width + 7) / 8, (v.extent.height + 7) / 8, 1);
        barrier(cmd, v.rtShadow.image, general, general, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, fragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                color);
        return true;
    }

    // ---------------------------------------------------------------- reflections

    VkDescriptorSetLayout reflectSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool reflectPool = VK_NULL_HANDLE;
    VkPipelineLayout reflectLayout = VK_NULL_HANDLE;
    VkPipeline hizPipeline = VK_NULL_HANDLE, ssrPipeline = VK_NULL_HANDLE, reflectTemporalPipeline = VK_NULL_HANDLE;
    VkPipeline reflectSpatialPipeline = VK_NULL_HANDLE, rtReflectPipeline = VK_NULL_HANDLE;
    bool frameReflect = false;

    void initReflections()
    {
        LILA_ZONE();
        constexpr auto image = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        constexpr auto stage = VK_SHADER_STAGE_COMPUTE_BIT;
        std::vector<VkDescriptorSetLayoutBinding> b = {
            {0, image, 1, stage, nullptr}, {1, image, 1, stage, nullptr},   {2, image, 1, stage, nullptr}, {3, image, 1, stage, nullptr},
            {4, storage, 1, stage, nullptr}, {5, image, 1, stage, nullptr}, {6, image, 1, stage, nullptr}, {7, storage, 1, stage, nullptr},
        };
        if (vk.rayQuery)
        {
            b.push_back({8, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, stage, nullptr});
            b.push_back({9, image, 1, stage, nullptr});
            b.push_back({10, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, stage, nullptr});
        }
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.bindingCount = uint32_t(b.size());
        lci.pBindings = b.data();
        if (vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &reflectSetLayout) != VK_SUCCESS)
            return;
        constexpr uint32_t kSets = 64 * (kMaxHizLevels + 7);
        const VkDescriptorPoolSize sizes[4] = {{image, kSets * 6}, {storage, kSets * 2}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kSets},
                                               {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kSets}};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pci.maxSets = kSets;
        pci.poolSizeCount = vk.rayQuery ? 4 : 2;
        pci.pPoolSizes = sizes;
        vkCreateDescriptorPool(vk.device, &pci, nullptr, &reflectPool);
        reflectLayout = compute::pipelineLayout(vk, sizeof(ReflectPush), stage, std::span(&reflectSetLayout, 1));
        if (VkShaderModule mod = module(loadSpirv("reflect.spv")))
        {
            hizPipeline = buildCompute(reflectLayout, mod, "hizCS");
            ssrPipeline = buildCompute(reflectLayout, mod, "ssrCS");
            reflectTemporalPipeline = buildCompute(reflectLayout, mod, "temporalCS");
            reflectSpatialPipeline = buildCompute(reflectLayout, mod, "spatialCS");
            vkDestroyShaderModule(vk.device, mod, nullptr);
        }
        if (vk.rayQuery)
            if (VkShaderModule mod = module(loadSpirv("rtreflect.spv")))
            {
                rtReflectPipeline = buildCompute(reflectLayout, mod, "rtReflectCS");
                vkDestroyShaderModule(vk.device, mod, nullptr);
            }
    }

    void destroyReflections()
    {
        for (VkPipeline* p : {&hizPipeline, &ssrPipeline, &reflectTemporalPipeline, &reflectSpatialPipeline, &rtReflectPipeline})
        {
            if (*p)
                vkDestroyPipeline(vk.device, *p, nullptr);
            *p = VK_NULL_HANDLE;
        }
        if (reflectLayout)
            vkDestroyPipelineLayout(vk.device, reflectLayout, nullptr);
        if (reflectPool)
            vkDestroyDescriptorPool(vk.device, reflectPool, nullptr);
        if (reflectSetLayout)
            vkDestroyDescriptorSetLayout(vk.device, reflectSetLayout, nullptr);
        reflectLayout = VK_NULL_HANDLE;
        reflectPool = VK_NULL_HANDLE;
        reflectSetLayout = VK_NULL_HANDLE;
    }

    /** The hierarchical depth, the half-resolution reflection images and the sets the reflection passes read them through. */
    void createReflectTargets(Viewport& v, VkExtent2D extent)
    {
        if (!reflectSetLayout || !v.reflectTraceSets[0])
            return;
        LILA_ZONE();
        constexpr auto usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const VkExtent2D half{std::max((extent.width + 1) / 2, 1u), std::max((extent.height + 1) / 2, 1u)};
        v.hizLevels = std::min(kMaxHizLevels, uint32_t(std::floor(std::log2(double(std::max(extent.width, extent.height))))) + 1);
        v.hiz = createLevels(VK_FORMAT_R32_SFLOAT, usage, extent, v.hizLevels, v.hizViews);
        v.reflectRaw = createImage(kReflectFormat, usage, half, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.reflectOut = createImage(kReflectFormat, usage, half, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        for (Image& h : v.reflectHistory)
            h = createImage(kReflectFormat, usage, half, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.reflectHistoryValid = false;
        v.reflectImagesReady = false;
        v.reflectTlasGeneration = 0;
        v.reflectEnvEpoch = ~uint64_t(0);
        if (!v.hiz.image)
            return;

        constexpr auto sampler = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto depthRead = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        constexpr auto shaderRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        auto prepass = [&](VkDescriptorSet set) {
            writeImage(set, 0, sampler, v.aoDepth.view, depthRead);
            writeImage(set, 1, sampler, v.aoNormal.view, shaderRead);
        };
        for (uint32_t l = 0; l < v.hizLevels; ++l)
        {
            prepass(v.hizSets[l]);
            writeImage(v.hizSets[l], 3, sampler, v.hiz.view, general);
            writeImage(v.hizSets[l], 7, storage, v.hizViews[l], general);
        }
        const std::pair<VkImageView, VkImageLayout> colors[3] = {
            {v.scene.view, shaderRead}, {v.history[0].view, general}, {v.history[1].view, general}};
        for (int k = 0; k < 3; ++k)
        {
            VkDescriptorSet set = v.reflectTraceSets[k];
            prepass(set);
            writeImage(set, 2, sampler, colors[k].first, colors[k].second, linearSampler);
            writeImage(set, 3, sampler, v.hiz.view, general);
            writeImage(set, 4, storage, v.reflectRaw.view, general);
        }
        for (int i = 0; i < 2; ++i)
        {
            prepass(v.reflectTemporalSets[i]);
            writeImage(v.reflectTemporalSets[i], 4, storage, v.reflectHistory[i].view, general);
            writeImage(v.reflectTemporalSets[i], 5, sampler, v.reflectRaw.view, general);
            writeImage(v.reflectTemporalSets[i], 6, sampler, v.reflectHistory[1 - i].view, general, linearSampler);
            prepass(v.reflectSpatialSets[i]);
            writeImage(v.reflectSpatialSets[i], 4, storage, v.reflectOut.view, general);
            writeImage(v.reflectSpatialSets[i], 5, sampler, v.reflectHistory[i].view, general);
        }
        writeImage(v.aoSampleSet, 5, sampler, v.reflectOut.view, general);
    }

    /** Points the trace sets at the current acceleration structure and environment, waiting for the frame that may still read them. */
    void updateReflectSets(Viewport& v, bool traced)
    {
        const bool tlasChanged = traced && v.reflectTlasGeneration != tlasGeneration;
        const bool envChanged = traced && v.reflectEnvEpoch != uploadEpoch;
        if (!tlasChanged && !envChanged)
            return;
        Frame& other = v.frames[(v.frameIndex + 1) % kFramesInFlight];
        vkWaitForFences(vk.device, 1, &other.fence, VK_TRUE, UINT64_MAX);
        for (VkDescriptorSet set : v.reflectTraceSets)
        {
            if (tlasChanged)
            {
                VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
                as.accelerationStructureCount = 1;
                as.pAccelerationStructures = &tlas;
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.pNext = &as;
                w.dstSet = set;
                w.dstBinding = 8;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
                vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
            }
            if (envChanged)
            {
                writeImage(set, 9, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, envCube.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, envSampler);
                VkDescriptorBufferInfo ubo{envUniforms.buffer, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = set;
                w.dstBinding = 10;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                w.pBufferInfo = &ubo;
                vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
            }
        }
        if (tlasChanged)
            v.reflectTlasGeneration = tlasGeneration;
        if (envChanged)
            v.reflectEnvEpoch = uploadEpoch;
    }

    /**
     * Reflections from the prepass into v.reflectOut: ray traced when asked for and the GPU can, else screen space from
     * last frame's picture. 0 when neither ran (the environment alone reflects), 1 screen space, 2 ray traced; note says
     * why it isn't what was asked for.
     */
    int recordReflections(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, const glm::mat4& viewProj, float weight, bool clip,
                          std::string& note)
    {
        if (!v.reflectRaw.image || !reflectTemporalPipeline || !reflectSpatialPipeline)
        {
            note = "Reflections are unavailable on this GPU: environment only";
            return 0;
        }
        int mode = 0;
        if (s.reflections == FrameState::Reflections::RayTraced)
        {
            if (!vk.rayQuery || !rtReflectPipeline)
                note = "No ray tracing on this GPU: screen space";
            else if (!buildSceneTlas(cmd, f) || !frameTraceTable)
                note = "Nothing to trace: screen space";
            else
                mode = 2;
        }
        if (mode == 0)
        {
            if (ssrPipeline && hizPipeline && v.lastComposeInput >= 0)
                mode = 1;
            else
            {
                note = "Screen space reflections start with the next frame: environment only";
                return 0;
            }
        }
        LILA_ZONE();
        try
        {
            if (f.reflectParams.size < sizeof(ReflectParams))
                f.reflectParams = compute::makeBuffer(vk, sizeof(ReflectParams), 0, compute::Host::Write);
        }
        catch (const std::exception& e)
        {
            log::error("render: {}", e.what());
            note = "Out of memory for reflections: environment only";
            return 0;
        }
        updateReflectSets(v, mode == 2);

        const glm::uvec2 half((v.extent.width + 1) / 2, (v.extent.height + 1) / 2);
        ReflectParams p;
        p.invViewProj = glm::inverse(viewProj);
        p.prevViewProj = glm::mat4(v.prevViewProj * glm::translate(glm::dmat4(1.0), s.renderOrigin - v.prevOrigin));
        p.viewProj = viewProj;
        p.size = glm::vec4(float(half.x), float(half.y), float(v.extent.width), float(v.extent.height));
        const bool reset = !v.reflectHistoryValid;
        p.params = glm::vec4(float(frameCounter % 65536), std::clamp(s.reflectionCutoff, 0.05f, 1.0f), reset ? 1.0f : std::clamp(weight, 0.0f, 1.0f),
                             clip ? 1.0f : 0.0f);
        const glm::vec4 env = envParams(s);
        p.env = glm::vec4(env.x, env.y, env.z, s.zUp ? 1.0f : 0.0f);
        p.extra = glm::vec4(s.envLightSaturation, 1.0f / std::max(v.prevExposure, 1e-6f), std::max(s.reflectionDistance, 1.0f), float(v.hizLevels));
        p.instances = frameTraceTable;
        p.lights = frameLightAddress;
        p.lightCount = frameLightCount;
        p.traceShadows = s.rtShadows ? 1u : 0u;
        std::memcpy(f.reflectParams.mapped, &p, sizeof(p));
        vmaFlushAllocation(vk.allocator, f.reflectParams.alloc, 0, VK_WHOLE_SIZE);

        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
        constexpr auto write = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        if (!v.reflectImagesReady)
        {
            barrier(cmd, v.hiz.image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute, 0, compute, read | write, color, v.hizLevels);
            for (Image* img : {&v.reflectRaw, &v.reflectOut, &v.reflectHistory[0], &v.reflectHistory[1]})
                barrier(cmd, img->image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute | fragment, 0, compute, read | write, color);
            v.reflectImagesReady = true;
        }
        ReflectPush push;
        push.params = f.reflectParams.address;
        auto dispatch = [&](VkPipeline pipeline, VkDescriptorSet set, glm::uvec2 size) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, reflectLayout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cmd, reflectLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            vkCmdDispatch(cmd, (size.x + 7) / 8, (size.y + 7) / 8, 1);
        };
        barrier(cmd, v.reflectRaw.image, general, general, compute | fragment, read, compute, write, color);
        if (mode == 1)
        {
            barrier(cmd, v.hiz.image, general, general, compute, read, compute, write, color, v.hizLevels);
            for (uint32_t l = 0; l < v.hizLevels; ++l)
            {
                push.level = l;
                dispatch(hizPipeline, v.hizSets[l], glm::uvec2(std::max(v.extent.width >> l, 1u), std::max(v.extent.height >> l, 1u)));
                barrier(cmd, v.hiz.image, general, general, compute, write, compute, read | write, color, v.hizLevels);
            }
            push.level = 0;
            dispatch(ssrPipeline, v.reflectTraceSets[std::clamp(v.lastComposeInput, 0, 2)], half);
        }
        else
            dispatch(rtReflectPipeline, v.reflectTraceSets[0], half);
        barrier(cmd, v.reflectRaw.image, general, general, compute, write, compute, read, color);
        const int out = v.reflectHistoryIndex ^ 1;
        barrier(cmd, v.reflectHistory[out].image, general, general, compute | fragment, read, compute, write, color);
        dispatch(reflectTemporalPipeline, v.reflectTemporalSets[out], half);
        barrier(cmd, v.reflectHistory[out].image, general, general, compute, write, compute, read, color);
        barrier(cmd, v.reflectOut.image, general, general, fragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, compute, write, color);
        dispatch(reflectSpatialPipeline, v.reflectSpatialSets[out], half);
        barrier(cmd, v.reflectOut.image, general, general, compute, write, fragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, color);
        v.reflectHistoryIndex = out;
        v.reflectHistoryValid = true;
        return mode;
    }

    // ---------------------------------------------------------------- viewport depth of field and motion blur

    VkDescriptorSetLayout filmSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout filmLayout = VK_NULL_HANDLE;
    VkPipeline dofPipeline = VK_NULL_HANDLE, motionPipeline = VK_NULL_HANDLE;

    void initFilm()
    {
        if (!reflectPool)
            return;
        LILA_ZONE();
        constexpr auto stage = VK_SHADER_STAGE_COMPUTE_BIT;
        const VkDescriptorSetLayoutBinding b[3] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stage, nullptr},
                                                   {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stage, nullptr},
                                                   {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, stage, nullptr}};
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.bindingCount = 3;
        lci.pBindings = b;
        if (vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &filmSetLayout) != VK_SUCCESS)
            return;
        filmLayout = compute::pipelineLayout(vk, sizeof(ReflectPush), stage, std::span(&filmSetLayout, 1));
        if (VkShaderModule mod = module(loadSpirv("film.spv")))
        {
            dofPipeline = buildCompute(filmLayout, mod, "dofCS");
            motionPipeline = buildCompute(filmLayout, mod, "motionCS");
            vkDestroyShaderModule(vk.device, mod, nullptr);
        }
    }

    void destroyFilm()
    {
        for (VkPipeline* p : {&dofPipeline, &motionPipeline})
        {
            if (*p)
                vkDestroyPipeline(vk.device, *p, nullptr);
            *p = VK_NULL_HANDLE;
        }
        if (filmLayout)
            vkDestroyPipelineLayout(vk.device, filmLayout, nullptr);
        if (filmSetLayout)
            vkDestroyDescriptorSetLayout(vk.device, filmSetLayout, nullptr);
        filmLayout = VK_NULL_HANDLE;
        filmSetLayout = VK_NULL_HANDLE;
    }

    /** Two full-resolution film images (the compose pass's fourth input is film[0]) and the sets writing them. */
    void createFilmTargets(Viewport& v, VkExtent2D extent)
    {
        constexpr auto sampler = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto shaderRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        constexpr auto depthRead = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        for (Image& img : v.film)
            img = createImage(kHistoryFormat, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, extent, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT);
        v.filmReady = false;
        if (!filmSetLayout || !v.filmSets[0][0][0])
            return;
        const bool msaa = vk.msaa != VK_SAMPLE_COUNT_1_BIT;
        const VkImageView depths[2] = {msaa ? v.sceneDepth.view : v.depth.view, v.aoDepth.view};
        const std::pair<VkImageView, VkImageLayout> inputs[kComposeInputs] = {
            {v.scene.view, shaderRead}, {v.history[0].view, general}, {v.history[1].view, general}, {v.film[1].view, general}};
        for (int k = 0; k < kComposeInputs; ++k)
            for (int d = 0; d < 2; ++d)
                for (int o = 0; o < 2; ++o)
                {
                    VkDescriptorSet set = v.filmSets[k][d][o];
                    writeImage(set, 0, sampler, inputs[k].first, inputs[k].second, linearSampler);
                    writeImage(set, 1, sampler, depths[d], depthRead);
                    writeImage(set, 2, storage, v.film[o].view, general);
                }
    }

    /**
     * Viewport depth of field and motion blur from compose input `input` into film[0], through film[1] when both run.
     * The compose input to use after, or `input` when neither ran.
     */
    int recordFilm(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, int input, bool depthIsAo, bool depthReadOnly)
    {
        const bool perspective = s.proj[3][3] == 0.0;
        const bool dof = s.viewportDof && s.lensRadius > 0.0f && perspective && dofPipeline;
        const bool motion = s.viewportMotionBlur && s.shutter > 0.0f && motionPipeline && v.filmPrevValid;
        if ((!dof && !motion) || s.accumulateOnly || s.externalScene || !v.filmSets[0][0][0] || !v.film[0].image)
            return input;
        LILA_ZONE();
        try
        {
            if (f.filmParams.size < sizeof(FilmParams))
                f.filmParams = compute::makeBuffer(vk, sizeof(FilmParams), 0, compute::Host::Write);
        }
        catch (const std::exception& e)
        {
            log::error("render: {}", e.what());
            return input;
        }
        FilmParams p{};
        const glm::dmat4 viewProj = s.proj * s.view;
        p.invViewProj = glm::mat4(glm::inverse(viewProj));
        p.prevViewProj = glm::mat4(v.filmPrevViewProj * glm::translate(glm::dmat4(1.0), s.renderOrigin - v.filmPrevOrigin));
        p.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
        p.dof = glm::vec4(s.lensRadius, std::max(s.focusDistance, 0.1f), float(s.proj[1][1]) * float(v.extent.height) * 0.5f,
                          std::min(32.0f, float(v.extent.height) * 0.03f));
        p.dof2 = glm::vec4(float(s.apertureBlades), glm::radians(s.apertureRotation), std::max(s.anamorphicSqueeze, 1.0f), 0.35f);
        p.mb = glm::vec4(std::clamp(s.shutter, 0.0f, 1.0f), std::min(48.0f, float(v.extent.width) * 0.05f), 0.0f, 0.0f);
        const glm::dmat4 invProj = glm::inverse(s.proj);
        p.depthToView = glm::vec4(float(invProj[2][2]), float(invProj[3][2]), float(invProj[2][3]), float(invProj[3][3]));
        std::memcpy(f.filmParams.mapped, &p, sizeof(p));
        vmaFlushAllocation(vk.allocator, f.filmParams.alloc, 0, VK_WHOLE_SIZE);

        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        constexpr auto write = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        if (!v.filmReady)
        {
            for (Image& img : v.film)
                barrier(cmd, img.image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute | fragment, 0, compute, read | write, color);
            v.filmReady = true;
        }
        const VkImage depthImage = depthIsAo ? v.aoDepth.image : (vk.msaa != VK_SAMPLE_COUNT_1_BIT ? v.sceneDepth.image : v.depth.image);
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto depthAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        if (!depthReadOnly)
            barrier(cmd, depthImage, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depthStage, depthAccess,
                    compute, read, VK_IMAGE_ASPECT_DEPTH_BIT);
        ReflectPush push;
        push.params = f.filmParams.address;
        const int d = depthIsAo ? 1 : 0;
        auto run = [&](VkPipeline pipeline, int from, int to) {
            barrier(cmd, v.film[to].image, general, general, compute | fragment, read, compute, write, color);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, filmLayout, 0, 1, &v.filmSets[from][d][to], 0, nullptr);
            vkCmdPushConstants(cmd, filmLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            vkCmdDispatch(cmd, (v.extent.width + 7) / 8, (v.extent.height + 7) / 8, 1);
            barrier(cmd, v.film[to].image, general, general, compute, write, compute | fragment, read, color);
        };
        if (dof && motion)
        {
            run(dofPipeline, input, 1);
            run(motionPipeline, 3, 0);
        }
        else
            run(dof ? dofPipeline : motionPipeline, input, 0);
        if (!depthReadOnly)
            barrier(cmd, depthImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, compute, 0, depthStage,
                    depthAccess, VK_IMAGE_ASPECT_DEPTH_BIT);
        f.dofTimed = dof;
        f.motionBlurTimed = motion;
        return 3;
    }

    // ---------------------------------------------------------------- lens flares

    VkDescriptorSetLayout flareSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout flareLayout = VK_NULL_HANDLE;
    VkPipeline flareBrightPipeline = VK_NULL_HANDLE, flareVisibilityPipeline = VK_NULL_HANDLE, flarePipeline = VK_NULL_HANDLE;
    /** Post images (lens dirt) by PostImage::key. */
    std::unordered_map<uint64_t, Image> postImages;

    void initFlares()
    {
        if (!reflectPool)
            return;
        LILA_ZONE();
        constexpr auto image = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        constexpr auto stage = VK_SHADER_STAGE_COMPUTE_BIT;
        const VkDescriptorSetLayoutBinding b[6] = {{0, image, 1, stage, nullptr},   {1, image, 1, stage, nullptr},   {2, image, 1, stage, nullptr},
                                                   {3, storage, 1, stage, nullptr}, {4, storage, 1, stage, nullptr}, {5, storage, 1, stage, nullptr}};
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.bindingCount = 6;
        lci.pBindings = b;
        if (vkCreateDescriptorSetLayout(vk.device, &lci, nullptr, &flareSetLayout) != VK_SUCCESS)
            return;
        flareLayout = compute::pipelineLayout(vk, sizeof(ReflectPush), stage, std::span(&flareSetLayout, 1));
        if (VkShaderModule mod = module(loadSpirv("flare.spv")))
        {
            flareBrightPipeline = buildCompute(flareLayout, mod, "brightCS");
            flareVisibilityPipeline = buildCompute(flareLayout, mod, "visibilityCS");
            flarePipeline = buildCompute(flareLayout, mod, "flareCS");
            vkDestroyShaderModule(vk.device, mod, nullptr);
        }
    }

    void destroyFlares()
    {
        for (VkPipeline* p : {&flareBrightPipeline, &flareVisibilityPipeline, &flarePipeline})
        {
            if (*p)
                vkDestroyPipeline(vk.device, *p, nullptr);
            *p = VK_NULL_HANDLE;
        }
        if (flareLayout)
            vkDestroyPipelineLayout(vk.device, flareLayout, nullptr);
        if (flareSetLayout)
            vkDestroyDescriptorSetLayout(vk.device, flareSetLayout, nullptr);
        flareLayout = VK_NULL_HANDLE;
        flareSetLayout = VK_NULL_HANDLE;
        for (auto& [key, img] : postImages)
            destroyImage(img);
        postImages.clear();
    }

    /** The quarter-resolution bright pass and flare, the light visibility, and their sets (one per compose input and depth). */
    void createFlareTargets(Viewport& v, VkExtent2D extent)
    {
        constexpr auto sampler = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto shaderRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        constexpr auto depthRead = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        constexpr auto usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const VkExtent2D quarter{std::max((extent.width + 3) / 4, 1u), std::max((extent.height + 3) / 4, 1u)};
        v.flareBright = createImage(VK_FORMAT_R16G16B16A16_SFLOAT, usage, quarter, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.flareOut = createImage(VK_FORMAT_R16G16B16A16_SFLOAT, usage, quarter, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.flareVisibility = createImage(VK_FORMAT_R32_SFLOAT, usage, {kMaxFlareLights, 1}, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.flareImagesReady = false;
        v.dirtKey = 0;
        for (VkDescriptorSet set : v.composeSets)
        {
            writeImage(set, 6, sampler, v.flareOut.view, general, linearSampler);
            writeImage(set, 7, sampler, whiteAo.view, shaderRead, linearSampler);
        }
        if (!flareSetLayout || !v.flareSets[0][0])
            return;
        const bool msaa = vk.msaa != VK_SAMPLE_COUNT_1_BIT;
        const VkImageView depths[2] = {msaa ? v.sceneDepth.view : v.depth.view, v.aoDepth.view};
        const std::pair<VkImageView, VkImageLayout> colors[kComposeInputs] = {
            {v.scene.view, shaderRead}, {v.history[0].view, general}, {v.history[1].view, general}, {v.film[0].view, general}};
        for (int k = 0; k < kComposeInputs; ++k)
            for (int d = 0; d < 2; ++d)
            {
                VkDescriptorSet set = v.flareSets[k][d];
                writeImage(set, 0, sampler, colors[k].first, colors[k].second, linearSampler);
                writeImage(set, 1, sampler, depths[d], depthRead);
                writeImage(set, 2, sampler, v.flareBright.view, general, linearSampler);
                writeImage(set, 3, storage, v.flareBright.view, general);
                writeImage(set, 4, storage, v.flareOut.view, general);
                writeImage(set, 5, storage, v.flareVisibility.view, general);
            }
    }

    /** A post image's view (lens dirt), uploaded the first time it is seen. */
    VkImageView postImageView(VkCommandBuffer cmd, Frame& f, const std::shared_ptr<const PostImage>& img)
    {
        if (!img || img->width <= 0 || img->height <= 0 || img->rgba.size() < size_t(img->width) * img->height * 4)
            return VK_NULL_HANDLE;
        auto it = postImages.find(img->key);
        if (it != postImages.end())
            return it->second.view;
        Image out = createImage(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                {uint32_t(img->width), uint32_t(img->height)}, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!out.image)
            return VK_NULL_HANDLE;
        AllocatedBuffer staging = createBuffer(img->rgba.data(), img->rgba.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        f.staging.push_back(staging);
        barrier(cmd, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {uint32_t(img->width), uint32_t(img->height), 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, out.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier(cmd, out.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        return postImages.emplace(img->key, out).first->second.view;
    }

    /**
     * Lens flare into v.flareOut from the compose input and the frame's depth: the picture's own (bright pass, ghosts,
     * halo, rays, streaks) when it has some, and each flaring light's. False when there is nothing to flare.
     */
    bool recordFlare(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, int input, bool depthIsAo, bool depthReadOnly)
    {
        const LensFlare& lf = s.post.flare;
        if (!s.post.effects || !flarePipeline || !v.flareSets[0][0] || !v.flareOut.image || s.externalScene)
            return false;
        FlareParams p{};
        const glm::dmat4 viewProj = s.proj * s.view;
        int lights = 0;
        for (const LightDraw& l : s.lights)
        {
            if (!l.lensFlare || lights >= int(kMaxFlareLights))
                continue;
            const bool sun = l.kind == LightDraw::Directional;
            const glm::dvec4 clip = viewProj * (sun ? glm::dvec4(-glm::dvec3(glm::normalize(l.direction)), 0.0) : glm::dvec4(l.position, 1.0));
            FlareLight& fl = p.lights[lights];
            if (clip.w <= 1e-6)
                continue;
            const glm::dvec3 ndc = glm::dvec3(clip) / clip.w;
            fl.screen = glm::vec4(float(ndc.x * 0.5 + 0.5), float(ndc.y * 0.5 + 0.5), sun ? 0.0f : float(ndc.z), 1.0f);
            // How bright the light looks from here: its radiance, falling off with distance (metres) for lights at a point.
            const double metres = sun ? 1.0 : std::max(glm::length(l.position - s.eye) * 0.01, 0.1);
            const float falloff = sun ? 1.0f : float(1.0 / std::max(metres * metres, 1.0));
            fl.color = glm::vec4(l.radiance * (l.lensFlareIntensity * falloff * s.exposure * 0.25f), l.lensFlareScale);
            ++lights;
        }
        const bool own = lf.intensity > 0.0f;
        if (!own && lights == 0)
            return false;
        LILA_ZONE();
        try
        {
            if (f.flareParams.size < sizeof(FlareParams))
                f.flareParams = compute::makeBuffer(vk, sizeof(FlareParams), 0, compute::Host::Write);
        }
        catch (const std::exception& e)
        {
            log::error("render: {}", e.what());
            return false;
        }
        const glm::uvec2 quarter((v.extent.width + 3) / 4, (v.extent.height + 3) / 4);
        p.size = glm::vec4(float(quarter.x), float(quarter.y), float(v.extent.width), float(v.extent.height));
        p.a = glm::vec4(std::max(lf.threshold, 0.0f), std::clamp(lf.ghosts, 0.0f, 8.0f), lf.ghostSpacing, lf.chroma);
        p.b = glm::vec4(lf.halo, lf.haloRadius, lf.starburst, lf.streakLength);
        const int blades = lf.blades > 0 ? lf.blades : 6;
        // An odd count of blades draws twice as many rays as blades; an even count, one ray pair per blade pair.
        p.c = glm::vec4(float(blades % 2 ? blades * 2 : blades), glm::radians(lf.bladeRotation), lf.anamorphic, std::max(lf.squeeze, 1.0f));
        p.tint = glm::vec4(lf.anamorphicTint, float(v.extent.width) / float(std::max(v.extent.height, 1u)));
        p.d = glm::vec4(float(lights), s.accumulateOnly || v.offscreen ? 1.0f : 0.35f, own ? 1.0f : 0.0f, 6.0f);
        std::memcpy(f.flareParams.mapped, &p, sizeof(p));
        vmaFlushAllocation(vk.allocator, f.flareParams.alloc, 0, VK_WHOLE_SIZE);

        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
        constexpr auto write = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        if (!v.flareImagesReady)
        {
            for (Image* img : {&v.flareBright, &v.flareOut, &v.flareVisibility})
                barrier(cmd, img->image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute | fragment, 0, compute | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                        read | write | VK_ACCESS_2_TRANSFER_WRITE_BIT, color);
            const VkClearColorValue zero{};
            const VkImageSubresourceRange range{color, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, v.flareVisibility.image, general, &zero, 1, &range);
            barrier(cmd, v.flareVisibility.image, general, general, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, compute,
                    read | write, color);
            v.flareImagesReady = true;
        }
        const VkImage depthImage = depthIsAo ? v.aoDepth.image : (vk.msaa != VK_SAMPLE_COUNT_1_BIT ? v.sceneDepth.image : v.depth.image);
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto depthAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        if (lights > 0 && !depthReadOnly)
            barrier(cmd, depthImage, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depthStage, depthAccess,
                    compute, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkDescriptorSet set = v.flareSets[std::clamp(input, 0, kComposeInputs - 1)][depthIsAo ? 1 : 0];
        ReflectPush push;
        push.params = f.flareParams.address;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flareLayout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, flareLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        barrier(cmd, v.flareOut.image, general, general, fragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, compute, write, color);
        if (own)
        {
            barrier(cmd, v.flareBright.image, general, general, compute, read, compute, write, color);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flareBrightPipeline);
            vkCmdDispatch(cmd, (quarter.x + 7) / 8, (quarter.y + 7) / 8, 1);
            barrier(cmd, v.flareBright.image, general, general, compute, write, compute, read, color);
        }
        if (lights > 0)
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flareVisibilityPipeline);
            vkCmdDispatch(cmd, uint32_t(lights), 1, 1);
            barrier(cmd, v.flareVisibility.image, general, general, compute, write, compute, read | write, color);
            if (!depthReadOnly)
                barrier(cmd, depthImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, compute, 0, depthStage,
                        depthAccess, VK_IMAGE_ASPECT_DEPTH_BIT);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flarePipeline);
        vkCmdDispatch(cmd, (quarter.x + 7) / 8, (quarter.y + 7) / 8, 1);
        barrier(cmd, v.flareOut.image, general, general, compute, write, fragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, color);
        return true;
    }

    /** The live bevel's rounded normals from the prepass into v.bevel. */
    bool recordBevel(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, const glm::mat4& viewProj)
    {
        if (!v.bevelSet || !buildSceneTlas(cmd, f) || !frameTraceTable)
            return false;
        LILA_ZONE();
        if (v.bevelGeneration != tlasGeneration)
        {
            Frame& other = v.frames[(v.frameIndex + 1) % kFramesInFlight];
            vkWaitForFences(vk.device, 1, &other.fence, VK_TRUE, UINT64_MAX);
            VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
            as.accelerationStructureCount = 1;
            as.pAccelerationStructures = &tlas;
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.pNext = &as;
            w.dstSet = v.bevelSet;
            w.dstBinding = 2;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
            v.bevelGeneration = tlasGeneration;
        }
        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier(cmd, v.bevel.image, VK_IMAGE_LAYOUT_UNDEFINED, general, fragment, 0, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, color);
        struct
        {
            glm::mat4 invViewProj;
            glm::vec4 params;
            glm::vec4 size;
            uint64_t instances;
            uint64_t pad;
        } p;
        p.invViewProj = glm::inverse(viewProj);
        p.params = glm::vec4(0.0f, 0.0f, float(frameCounter % 65536), s.accumulateOnly ? 32.0f : 16.0f);
        p.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
        p.instances = frameTraceTable;
        p.pad = 0;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bevelPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bevelLayout, 0, 1, &v.bevelSet, 0, nullptr);
        vkCmdPushConstants(cmd, bevelLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, (v.extent.width + 7) / 8, (v.extent.height + 7) / 8, 1);
        barrier(cmd, v.bevel.image, general, general, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, fragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, color);
        return true;
    }

    /** Ray-traced AO from the prepass into aoRaw, then the shared denoise into aoFinal; false leaves it to GTAO. */
    bool recordRtao(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, const glm::mat4& viewProj)
    {
        if (!v.rtaoSet || !buildSceneTlas(cmd, f))
            return false;
        if (v.rtaoGeneration != tlasGeneration)
        {
            Frame& other = v.frames[(v.frameIndex + 1) % kFramesInFlight];
            vkWaitForFences(vk.device, 1, &other.fence, VK_TRUE, UINT64_MAX);
            VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
            as.accelerationStructureCount = 1;
            as.pAccelerationStructures = &tlas;
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.pNext = &as;
            w.dstSet = v.rtaoSet;
            w.dstBinding = 2;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            vkUpdateDescriptorSets(vk.device, 1, &w, 0, nullptr);
            v.rtaoGeneration = tlasGeneration;
        }
        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier(cmd, v.aoRaw.image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute, 0, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, color);
        struct
        {
            glm::mat4 invViewProj;
            glm::vec4 params;
            glm::vec4 size;
        } p;
        p.invViewProj = glm::inverse(viewProj);
        p.params = glm::vec4(std::max(s.aoRadius, 0.01f), std::max(s.aoIntensity, 0.0f), float(frameCounter % 65536), s.accumulateOnly ? 8.0f : 4.0f);
        p.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rtaoPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rtaoLayout, 0, 1, &v.rtaoSet, 0, nullptr);
        vkCmdPushConstants(cmd, rtaoLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, (v.extent.width + 7) / 8, (v.extent.height + 7) / 8, 1);
        barrier(cmd, v.aoRaw.image, general, general, compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, compute, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, color);
        recordDenoise(cmd, v, s);
        return true;
    }

    // ---------------------------------------------------------------- pipelines

    VkShaderModule module(const std::vector<uint32_t>& code) { return compute::shaderModule(vk, code); }

    bool canPresent(VkSurfaceKHR surface) const
    {
        VkBool32 supported = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(vk.physical, vk.queueFamily, surface, &supported);
        return supported == VK_TRUE;
    }

    /** Opaque when the surface allows it; otherwise the first mode it offers (some compositors only take inherit or premultiplied). */
    static VkCompositeAlphaFlagBitsKHR opaqueCompositeAlpha(VkCompositeAlphaFlagsKHR supported)
    {
        for (VkCompositeAlphaFlagBitsKHR mode : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
                                                 VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
            if (supported & mode)
                return mode;
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }

    /** A requested line width within what the device rasterizes. */
    float lineWidth(float w) const
    {
        if (!vk.wideLines)
            return 1.0f;
        const float* range = vk.properties.limits.lineWidthRange;
        return std::clamp(w, std::max(1.0f, range[0]), std::max(1.0f, range[1]));
    }

    VkPipeline buildPipeline(VkPipelineLayout layout, VkShaderModule mod, const char* vs, const char* ps, VkFormat format,
                             VkPrimitiveTopology topology, const VkPipelineVertexInputStateCreateInfo& vertexInput, bool depthWrite,
                             bool blend, bool depthTest = true, float depthBias = 0.0f, bool dynamicCull = false, bool singleSample = false,
                             bool dynamicLineWidth = false, const VkPipelineColorBlendAttachmentState* blendState = nullptr, bool withDepth = true,
                             bool withColor = true, const VkSpecializationInfo* spec = nullptr,
                             VkCompareOp compare = VK_COMPARE_OP_GREATER_OR_EQUAL)
    {
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, mod, vs, spec};
        stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, mod, ps, spec};

        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topology;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        // Reversed-Z: a positive bias pulls toward the camera, which keeps wireframes on top of their own faces.
        rs.depthBiasEnable = depthBias != 0.0f;
        rs.depthBiasConstantFactor = depthBias;
        rs.depthBiasSlopeFactor = depthBias != 0.0f ? 1.0f : 0.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = singleSample ? VK_SAMPLE_COUNT_1_BIT : vk.msaa;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthTestEnable = depthTest;
        ds.depthWriteEnable = depthWrite;
        ds.depthCompareOp = compare; // reversed-Z: GREATER_OR_EQUAL is in front
        VkPipelineColorBlendAttachmentState att{};
        att.colorWriteMask = 0xF;
        if (blend)
        {
            att.blendEnable = VK_TRUE;
            att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            att.colorBlendOp = VK_BLEND_OP_ADD;
            att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            att.alphaBlendOp = VK_BLEND_OP_ADD;
        }
        if (blendState)
            att = *blendState;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = withColor ? 1 : 0;
        cb.pAttachments = &att;
        VkDynamicState dyn[4] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t dynCount = 2;
        if (dynamicCull)
            dyn[dynCount++] = VK_DYNAMIC_STATE_CULL_MODE;
        if (dynamicLineWidth)
            dyn[dynCount++] = VK_DYNAMIC_STATE_LINE_WIDTH;
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = dynCount;
        dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = withColor ? 1 : 0;
        ri.pColorAttachmentFormats = &format;
        ri.depthAttachmentFormat = withDepth ? kDepthFormat : VK_FORMAT_UNDEFINED;

        VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pci.pNext = &ri;
        pci.stageCount = 2;
        pci.pStages = stages;
        pci.pVertexInputState = &vertexInput;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pDepthStencilState = &ds;
        pci.pColorBlendState = &cb;
        pci.pDynamicState = &dy;
        pci.layout = layout;
        VkPipeline p = VK_NULL_HANDLE;
        if (VkResult r = vkCreateGraphicsPipelines(vk.device, vk.pipelineCache, 1, &pci, nullptr, &p); r != VK_SUCCESS)
            vk.pipelineFailed(std::string(vs) + " / " + ps, r);
        return p;
    }

    /** Null under Basic: every compute pass is an effect the frame draws without. */
    VkPipeline buildCompute(VkPipelineLayout layout, VkShaderModule mod, const char* entry)
    {
        if (vk.basic)
            return VK_NULL_HANDLE;
        return compute::computePipeline(vk, layout, mod, entry);
    }

    void createPipelines(VkFormat format)
    {
        LILA_ZONE();

        driverGuard::Scope guard(kViewportGuard, !vk.basic);
        destroyPipelines();
        pipelineFormat = format;

        auto layoutFor = [&](uint32_t size, VkShaderStageFlags stages, VkDescriptorSetLayout set = VK_NULL_HANDLE) {
            return compute::pipelineLayout(vk, size, stages, set ? std::span(&set, 1) : std::span<const VkDescriptorSetLayout>());
        };
        gridLayout = layoutFor(sizeof(GridPush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
        linesLayout = layoutFor(sizeof(LinesPush), VK_SHADER_STAGE_VERTEX_BIT);
        pointsLayout = layoutFor(sizeof(PointsPush), VK_SHADER_STAGE_VERTEX_BIT);
        pointsCullLayout = layoutFor(sizeof(PointsCullPush), VK_SHADER_STAGE_COMPUTE_BIT);
        strandsLayout = layoutFor(sizeof(StrandsPush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
        if (VkShaderModule strands = module(loadSpirv("strands.spv")))
        {
            // No vertex input: the shader reads the points, segments and strands through the push constants' header.
            VkPipelineVertexInputStateCreateInfo svin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            strandsPipeline = buildPipeline(strandsLayout, strands, "strandsVS", "strandsPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, svin, true, false);
            strandsDepthPipeline = buildPipeline(strandsLayout, strands, "strandsVS", "strandsPS", VK_FORMAT_UNDEFINED, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, svin,
                                                 true, false, true, 0.0f, false, false, false, nullptr, true, false);
            vkDestroyShaderModule(vk.device, strands, nullptr);
        }
        cloudLayout = layoutFor(sizeof(CloudPush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
        if (VkShaderModule cloud = module(loadSpirv("pointcloud.spv")))
        {
            // No vertex input: the shader reads each node's packed points through the push constants.
            VkPipelineVertexInputStateCreateInfo cvin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            cloudPipeline = buildPipeline(cloudLayout, cloud, "cloudVS", "cloudPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, cvin, true, false);
            cloudTargetPipeline = buildPipeline(cloudLayout, cloud, "cloudVS", "cloudEdlTargetPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, cvin,
                                                true, false, true, 0.0f, false, true);
            cloudDepthPipeline = buildPipeline(cloudLayout, cloud, "cloudVS", "cloudPS", VK_FORMAT_UNDEFINED, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, cvin, true,
                                               false, true, 0.0f, false, false, false, nullptr, true, false);
            vkDestroyShaderModule(vk.device, cloud, nullptr);
        }
        splatLayout = layoutFor(sizeof(SplatPush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
        if (VkShaderModule splat = module(loadSpirv("splat.spv")))
        {
            // No vertex input: six corners per splat instance, the splat read through the push constants' order.
            VkPipelineVertexInputStateCreateInfo svin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            splatPipeline = buildPipeline(splatLayout, splat, "splatVS", "splatPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, svin, false, true);
            VkPipelineColorBlendAttachmentState noColor{};
            splatDepthPipeline = buildPipeline(splatLayout, splat, "splatVS", "splatDepthPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, svin, true,
                                               false, true, 0.0f, false, false, false, &noColor);
            splatSteadyPipeline = buildPipeline(splatLayout, splat, "splatVS", "splatDepthPS", VK_FORMAT_UNDEFINED, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, svin,
                                                true, false, true, 0.0f, false, false, false, nullptr, true, false);
            vkDestroyShaderModule(vk.device, splat, nullptr);
        }
        edlLayout = layoutFor(sizeof(EdlPush), VK_SHADER_STAGE_FRAGMENT_BIT, aoSampleLayout);
        if (VkShaderModule edl = module(loadSpirv("edl.spv")))
        {
            VkPipelineVertexInputStateCreateInfo evin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            edlPipeline = buildPipeline(edlLayout, edl, "edlVS", "edlPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, evin, true, false);
            vkDestroyShaderModule(vk.device, edl, nullptr);
        }
        overlayTrisLayout = layoutFor(sizeof(glm::vec2), VK_SHADER_STAGE_VERTEX_BIT, atlasSetLayout);

        VkShaderModule grid = module(loadSpirv("grid.spv"));
        VkShaderModule lines = module(loadSpirv("lines.spv"));

        VkPipelineVertexInputStateCreateInfo none{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        if (grid)
        {
            gridPipeline = buildPipeline(gridLayout, grid, "gridVS", "gridPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none, false, true);
            gridFramePipeline = buildPipeline(gridLayout, grid, "gridVS", "gridPS", format, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none, false, true);
        }

        VkVertexInputBindingDescription binding{0, sizeof(GpuLineVertex), VK_VERTEX_INPUT_RATE_VERTEX};
        VkVertexInputAttributeDescription attrs[2] = {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GpuLineVertex, pos)},
            {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(GpuLineVertex, color)},
        };
        VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vin.vertexBindingDescriptionCount = 1;
        vin.pVertexBindingDescriptions = &binding;
        vin.vertexAttributeDescriptionCount = 2;
        vin.pVertexAttributeDescriptions = attrs;
        if (lines)
        {
            linesPipeline = buildPipeline(linesLayout, lines, "linesVS", "linesPS", format, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, vin, true, false);
            overlayPipeline =
                buildPipeline(linesLayout, lines, "linesVS", "linesPS", format, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, vin, false, true, false);
            linesOnTopPipeline = buildPipeline(linesLayout, lines, "linesVS", "linesPS", format, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, vin, false,
                                               true, true, 0.0f, false, false, true);
            tris3dPipeline =
                buildPipeline(linesLayout, lines, "linesVS", "linesPS", format, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, vin, false, true, true, 2.0f);
            inkStrokePipeline =
                buildPipeline(linesLayout, lines, "linesVS", "linesPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, vin, true, true, true);
            // Hidden strokes: only where the scene is in front of them, writing no depth.
            inkHiddenPipeline = buildPipeline(linesLayout, lines, "linesVS", "linesPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, vin, false,
                                              true, true, 0.0f, false, false, false, nullptr, true, true, nullptr, VK_COMPARE_OP_LESS);
            linesOverPipeline = buildPipeline(linesLayout, lines, "linesVS", "linesPS", format, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, vin, false,
                                              true, false, 0.0f, false, false, true);
            if (VkShaderModule points = module(loadSpirv("points.spv")))
            {
                VkVertexInputBindingDescription pb{0, sizeof(PointVertex), VK_VERTEX_INPUT_RATE_VERTEX};
                VkVertexInputAttributeDescription pa[2] = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(PointVertex, pos)},
                                                           {1, 0, VK_FORMAT_R32_UINT, offsetof(PointVertex, state)}};
                VkPipelineVertexInputStateCreateInfo pvin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
                pvin.vertexBindingDescriptionCount = 1;
                pvin.pVertexBindingDescriptions = &pb;
                pvin.vertexAttributeDescriptionCount = 2;
                pvin.pVertexAttributeDescriptions = pa;
                pointsPipeline =
                    buildPipeline(pointsLayout, points, "pointsVS", "pointsPS", format, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, pvin, false, false, true);
                vkDestroyShaderModule(vk.device, points, nullptr);
            }
        }

        {
            const VkDescriptorSetLayout sets[3] = {envSetLayout, bindless ? bindlessLayout : materialSetLayout, aoSampleLayout};
            meshLayout = compute::pipelineLayout(vk, sizeof(MeshPush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, sets);
        }
        wireLayout = layoutFor(sizeof(WirePush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
        // The mesh and heightfield shaders take about a second each to compile cold, so they build on workers while the rest builds here.
        tbb::task_group heavy;
        // Basic builds the variants with its missing effects compiled out, and draws wireframes without the barycentric pass.
        const char* meshSpv = vk.basic ? (bindless ? "mesh_basic_bindless.spv" : "mesh_basic.spv") : (bindless ? "mesh_bindless.spv" : "mesh.spv");
        const char* hfSpv = vk.basic ? (bindless ? "heightfield_basic_bindless.spv" : "heightfield_basic.spv") : (bindless ? "heightfield_bindless.spv" : "heightfield.spv");
        VkShaderModule mesh = module(loadSpirv(meshSpv));
        VkShaderModule wired = mesh && vk.fragmentBarycentric && !vk.basic ? module(loadSpirv(bindless ? "mesh_bindless_wire.spv" : "mesh_wire.spv")) : VK_NULL_HANDLE;
        VkShaderModule hf = module(loadSpirv(hfSpv));
        VkVertexInputBindingDescription mb{0, sizeof(MeshVertex), VK_VERTEX_INPUT_RATE_VERTEX};
        VkVertexInputAttributeDescription ma[6] = {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(MeshVertex, pos)},
            {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(MeshVertex, normal)},
            {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(MeshVertex, tangent)},
            {3, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(MeshVertex, uv)},
            {4, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(MeshVertex, uv1)},
            {5, 0, VK_FORMAT_R16G16B16A16_SFLOAT, offsetof(MeshVertex, color)},
        };
        VkPipelineVertexInputStateCreateInfo mvin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        mvin.vertexBindingDescriptionCount = 1;
        mvin.pVertexBindingDescriptions = &mb;
        mvin.vertexAttributeDescriptionCount = 6;
        mvin.pVertexAttributeDescriptions = ma;
        const VkBool32 lean = VK_TRUE;
        const VkSpecializationMapEntry leanEntry{0, 0, sizeof(lean)};
        const VkSpecializationInfo leanSpec{1, &leanEntry, sizeof(lean), &lean};
        const VkSpecializationMapEntry plainEntries[2] = {{0, 0, sizeof(VkBool32)}, {1, sizeof(VkBool32), sizeof(VkBool32)}};
        const VkBool32 plainValues[2][2] = {{VK_FALSE, VK_TRUE}, {VK_TRUE, VK_TRUE}};
        const VkSpecializationInfo plainSpecs[2] = {{2, plainEntries, sizeof(plainValues[0]), plainValues[0]}, {2, plainEntries, sizeof(plainValues[1]), plainValues[1]}};
        auto plainPipelines = [&](VkShaderModule mod, const char* ps, int wire) {
            for (int l = 0; l < 2; ++l)
                heavy.run([&, mod, ps, wire, l] {
                    meshPlainPipelines[wire][l] = buildPipeline(meshLayout, mod, "meshVS", ps, sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, mvin, true, false,
                                                                true, 0.0f, true, false, false, nullptr, true, true, &plainSpecs[l]);
                });
        };
        constexpr auto tris = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        if (mesh)
        {
            heavy.run([&] { meshPipeline = buildPipeline(meshLayout, mesh, "meshVS", "meshPS", sceneFormat, tris, mvin, true, false, true, 0.0f, true); });
            heavy.run([&] {
                meshLeanPipeline = buildPipeline(meshLayout, mesh, "meshVS", "meshPS", sceneFormat, tris, mvin, true, false, true, 0.0f, true, false, false,
                                                 nullptr, true, true, &leanSpec);
            });
            plainPipelines(mesh, "meshPS", 0);
            heavy.run([&] { meshBlendPipeline = buildPipeline(meshLayout, mesh, "meshVS", "meshPS", sceneFormat, tris, mvin, false, true, true, 0.0f, true); });
            heavy.run([&] {
                prepassPipeline = buildPipeline(meshLayout, mesh, "meshVS", "prepassPS", kAoNormalFormat, tris, mvin, true, false, true, 0.0f, true, true);
            });
            if (!vk.basic)
                heavy.run([&] {
                    // Biased toward the camera: an id pixel whose depth comes out an ulp behind the prepass's would read as no object.
                    inkIdPipeline = buildPipeline(meshLayout, mesh, "meshVS", "inkIdPS", kInkIdFormat, tris, mvin, false, false, true, 1.0f, true, true);
                });
            heavy.run([&] {
                shadowPipeline = buildPipeline(meshLayout, mesh, "meshVS", "prepassPS", VK_FORMAT_UNDEFINED, tris, mvin, true, false, true, 0.0f, true, true,
                                               false, nullptr, true, false);
            });
            heavy.run([&] {
                meshDepthPipeline = buildPipeline(meshLayout, mesh, "meshVS", "prepassPS", VK_FORMAT_UNDEFINED, tris, mvin, true, false, true, 0.0f, true,
                                                  false, false, nullptr, true, false);
            });
            backgroundPipeline = buildPipeline(meshLayout, mesh, "backgroundVS", "backgroundPS", sceneFormat, tris, none, false, false, false);
            VkPipelineColorBlendAttachmentState over{};
            over.colorWriteMask = 0xF;
            over.blendEnable = VK_TRUE;
            over.srcColorBlendFactor = over.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            over.dstColorBlendFactor = over.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            over.colorBlendOp = over.alphaBlendOp = VK_BLEND_OP_ADD;
            if (!vk.basic)
                volumesOverPipeline = buildPipeline(meshLayout, mesh, "backgroundVS", "volumesOverPS", sceneFormat, tris, none, false, false, false, 0.0f,
                                                false, false, false, &over);
        }
        if (wired)
        {
            plainPipelines(wired, "meshWirePS", 1);
            heavy.run([&] { meshWirePipeline = buildPipeline(meshLayout, wired, "meshVS", "meshWirePS", sceneFormat, tris, mvin, true, false, true, 0.0f, true); });
            heavy.run([&] {
                meshWireLeanPipeline = buildPipeline(meshLayout, wired, "meshVS", "meshWirePS", sceneFormat, tris, mvin, true, false, true, 0.0f, true, false,
                                                     false, nullptr, true, true, &leanSpec);
            });
            heavy.run([&] {
                meshWireBlendPipeline = buildPipeline(meshLayout, wired, "meshVS", "meshWirePS", sceneFormat, tris, mvin, false, true, true, 0.0f, true);
            });
        }
        if (hf)
        {
            heavy.run([&] {
                heightfields.shaded = buildPipeline(meshLayout, hf, "heightfieldVS", "heightfieldPS", sceneFormat, tris, none, true, false, true, 0.0f, true);
            });
            heavy.run([&] {
                heightfields.wire = buildPipeline(meshLayout, hf, "heightfieldVS", "heightfieldWirePS", sceneFormat, tris, none, false, true, true, 0.0f, true);
            });
            heavy.run([&] {
                heightfields.prepass = buildPipeline(meshLayout, hf, "heightfieldVS", "heightfieldPrepassPS", kAoNormalFormat, tris, none, true, false, true,
                                                     0.0f, true, true);
            });
            heavy.run([&] {
                heightfields.shadow = buildPipeline(meshLayout, hf, "heightfieldVS", "heightfieldPrepassPS", VK_FORMAT_UNDEFINED, tris, none, true, false,
                                                    true, 0.0f, true, true, false, nullptr, true, false);
            });
            heavy.run([&] {
                heightfieldDepthPipeline = buildPipeline(meshLayout, hf, "heightfieldVS", "heightfieldPrepassPS", VK_FORMAT_UNDEFINED, tris, none, true, false,
                                                         true, 0.0f, true, false, false, nullptr, true, false);
            });
        }
        aoLayout = layoutFor(sizeof(AoPush), VK_SHADER_STAGE_COMPUTE_BIT, aoComputeLayout);
        if (rtaoSetLayout)
        {
            rtaoLayout = layoutFor(sizeof(glm::mat4) + 2 * sizeof(glm::vec4), VK_SHADER_STAGE_COMPUTE_BIT, rtaoSetLayout);
            if (VkShaderModule rt = module(loadSpirv("rtao.spv")))
            {
                rtaoPipeline = buildCompute(rtaoLayout, rt, "rtaoCS");
                vkDestroyShaderModule(vk.device, rt, nullptr);
            }
            bevelLayout = layoutFor(sizeof(glm::mat4) + 2 * sizeof(glm::vec4) + sizeof(uint64_t) * 2, VK_SHADER_STAGE_COMPUTE_BIT, rtaoSetLayout);
            if (VkShaderModule rt = module(loadSpirv("rtbevel.spv")))
            {
                bevelPipeline = buildCompute(bevelLayout, rt, "bevelCS");
                vkDestroyShaderModule(vk.device, rt, nullptr);
            }
            rtShadowLayout = layoutFor(sizeof(glm::mat4) + 10 * sizeof(glm::vec4), VK_SHADER_STAGE_COMPUTE_BIT, rtaoSetLayout);
            if (VkShaderModule rt = module(loadSpirv("rtshadow.spv")))
            {
                rtShadowPipeline = buildCompute(rtShadowLayout, rt, "shadowCS");
                vkDestroyShaderModule(vk.device, rt, nullptr);
            }
        }
        if (VkShaderModule cull = module(loadSpirv("points_cull.spv")))
        {
            pointsNearestPipeline = buildCompute(pointsCullLayout, cull, "pointsNearestCS");
            pointsKeepPipeline = buildCompute(pointsCullLayout, cull, "pointsKeepCS");
            vkDestroyShaderModule(vk.device, cull, nullptr);
        }
        if (VkShaderModule ao = module(loadSpirv("ao.spv")))
        {
            gtaoPipeline = buildCompute(aoLayout, ao, "gtaoCS");
            denoisePipeline = buildCompute(aoLayout, ao, "denoiseCS");
            vkDestroyShaderModule(vk.device, ao, nullptr);
        }
        aoApplyLayout = layoutFor(sizeof(glm::vec4), VK_SHADER_STAGE_FRAGMENT_BIT, aoSampleLayout);
        if (VkShaderModule apply = module(loadSpirv("ao_apply.spv")))
        {
            VkPipelineColorBlendAttachmentState multiply{};
            multiply.blendEnable = VK_TRUE;
            multiply.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
            multiply.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            multiply.colorBlendOp = VK_BLEND_OP_ADD;
            multiply.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            multiply.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            multiply.alphaBlendOp = VK_BLEND_OP_ADD;
            multiply.colorWriteMask = 0xF;
            aoApplyPipeline = buildPipeline(aoApplyLayout, apply, "applyVS", "applyPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none, false,
                                            false, false, 0.0f, false, false, false, &multiply);
            vkDestroyShaderModule(vk.device, apply, nullptr);
        }
        postLayout = layoutFor(sizeof(PostPush), VK_SHADER_STAGE_FRAGMENT_BIT, aoSampleLayout);
        if (VkShaderModule post = module(loadSpirv("post.spv")))
        {
            postPipeline = buildPipeline(postLayout, post, "postVS", "postPS", format, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none, false, false, false);
            vkDestroyShaderModule(vk.device, post, nullptr);
        }
        inkLayout = layoutFor(sizeof(InkPush), VK_SHADER_STAGE_FRAGMENT_BIT, aoSampleLayout);
        if (VkShaderModule ink = vk.basic ? VK_NULL_HANDLE : module(loadSpirv("ink.spv")))
        {
            inkEdgePipeline = buildPipeline(inkLayout, ink, "inkVS", "inkEdgePS", VK_FORMAT_R32_UINT, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none, false, false,
                                            false, 0.0f, false, true, false, nullptr, false);
            // Lines add their colour and scale what is under them: rgb + dst * a.
            VkPipelineColorBlendAttachmentState inkBlend{};
            inkBlend.blendEnable = VK_TRUE;
            inkBlend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            inkBlend.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            inkBlend.colorBlendOp = VK_BLEND_OP_ADD;
            inkBlend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            inkBlend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            inkBlend.alphaBlendOp = VK_BLEND_OP_ADD;
            inkBlend.colorWriteMask = 0xF;
            inkDrawPipeline = buildPipeline(inkLayout, ink, "inkVS", "inkDrawPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none, true, false,
                                            true, 0.0f, false, false, false, &inkBlend);
            vkDestroyShaderModule(vk.device, ink, nullptr);
        }
        taaLayout = layoutFor(sizeof(TaaPush), VK_SHADER_STAGE_COMPUTE_BIT, aoComputeLayout);
        if (VkShaderModule taa = module(loadSpirv("taa.spv")))
        {
            taaPipeline = buildCompute(taaLayout, taa, "taaCS");
            vkDestroyShaderModule(vk.device, taa, nullptr);
        }
        composeLayout = layoutFor(sizeof(ComposePush), VK_SHADER_STAGE_FRAGMENT_BIT, composeSetLayout);
        bloomLayout = layoutFor(sizeof(BloomPush), VK_SHADER_STAGE_COMPUTE_BIT, postComputeLayout);
        if (VkShaderModule bloom = module(loadSpirv("bloom.spv")))
        {
            bloomDownPipeline = buildCompute(bloomLayout, bloom, "downCS");
            bloomUpPipeline = buildCompute(bloomLayout, bloom, "upCS");
            vkDestroyShaderModule(vk.device, bloom, nullptr);
        }
        exposureLayout = layoutFor(sizeof(ExposurePush), VK_SHADER_STAGE_COMPUTE_BIT, postComputeLayout);
        if (VkShaderModule exposure = module(loadSpirv("exposure.spv")))
        {
            histogramPipeline = buildCompute(exposureLayout, exposure, "histogramCS");
            averagePipeline = buildCompute(exposureLayout, exposure, "averageCS");
            vkDestroyShaderModule(vk.device, exposure, nullptr);
        }
        if (VkShaderModule compose = module(loadSpirv("compose.spv")))
        {
            composePipeline = buildPipeline(composeLayout, compose, "composeVS", "composePS", format, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none, false,
                                            false, false);
            composeSinglePipeline = buildPipeline(composeLayout, compose, "composeVS", "composePS", format, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none,
                                                  false, false, false, 0.0f, false, true, false, nullptr, false);
            VkPipelineColorBlendAttachmentState over{};
            over.blendEnable = VK_TRUE;
            over.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            over.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            over.colorBlendOp = VK_BLEND_OP_ADD;
            over.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            over.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            over.alphaBlendOp = VK_BLEND_OP_ADD;
            over.colorWriteMask = 0xF;
            composeOverPipeline = buildPipeline(composeLayout, compose, "composeVS", "composePS", format, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none,
                                                false, false, false, 0.0f, false, false, false, &over);
            vkDestroyShaderModule(vk.device, compose, nullptr);
        }
        contactLayout = layoutFor(sizeof(ContactPush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
        if (VkShaderModule contact = module(loadSpirv("contact.spv")))
        {
            contactPipeline = buildPipeline(contactLayout, contact, "contactVS", "contactPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none,
                                            false, true);
            vkDestroyShaderModule(vk.device, contact, nullptr);
        }
        if (VkShaderModule wire = module(loadSpirv("wire.spv")))
        {
            VkVertexInputBindingDescription wb{0, sizeof(glm::vec3), VK_VERTEX_INPUT_RATE_VERTEX};
            VkVertexInputAttributeDescription wa{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
            VkPipelineVertexInputStateCreateInfo wvin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            wvin.vertexBindingDescriptionCount = 1;
            wvin.pVertexBindingDescriptions = &wb;
            wvin.vertexAttributeDescriptionCount = 1;
            wvin.pVertexAttributeDescriptions = &wa;
            wirePipeline = buildPipeline(wireLayout, wire, "wireVS", "wirePS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, wvin, false, true, true, 0.0f,
                                         false, false, true);
            wireXrayPipeline = buildPipeline(wireLayout, wire, "wireVS", "wirePS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, wvin, false, true, false,
                                             0.0f, false, false, true);
            wireFramePipeline = buildPipeline(wireLayout, wire, "wireVS", "wirePS", format, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, wvin, false, true, true, 0.0f,
                                              false, false, true);
            wireXrayFramePipeline = buildPipeline(wireLayout, wire, "wireVS", "wirePS", format, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, wvin, false, true, false,
                                                  0.0f, false, false, true);
            VkPipelineColorBlendAttachmentState noColor{};
            wireCoverPipeline = buildPipeline(wireLayout, wire, "wireVS", "wirePS", format, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, wvin, true, false, true,
                                              0.0f, false, false, true, &noColor);
            vkDestroyShaderModule(vk.device, wire, nullptr);
        }

        if (VkShaderModule overlay = module(loadSpirv("overlay.spv")))
        {
            VkVertexInputBindingDescription ob{0, sizeof(OverlayVertex), VK_VERTEX_INPUT_RATE_VERTEX};
            VkVertexInputAttributeDescription oa[3] = {
                {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(OverlayVertex, pos)},
                {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(OverlayVertex, uv)},
                {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(OverlayVertex, color)},
            };
            VkPipelineVertexInputStateCreateInfo ovin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            ovin.vertexBindingDescriptionCount = 1;
            ovin.pVertexBindingDescriptions = &ob;
            ovin.vertexAttributeDescriptionCount = 3;
            ovin.pVertexAttributeDescriptions = oa;
            overlayTrisPipeline = buildPipeline(overlayTrisLayout, overlay, "overlayVS", "overlayPS", format,
                                                VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, ovin, false, true, false);
            vkDestroyShaderModule(vk.device, overlay, nullptr);
        }

        imagePlaneLayout = layoutFor(sizeof(ImagePlanePush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, materialSetLayout);
        if (VkShaderModule plane = module(loadSpirv("imageplane.spv")))
        {
            auto build = [&](bool depthWrite, bool depthTest) {
                return buildPipeline(imagePlaneLayout, plane, "imagePlaneVS", "imagePlanePS", format, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none,
                                     depthWrite, true, depthTest);
            };
            imageOverPipeline = build(false, false);
            imageDepthPipeline = build(true, true);
            imageBlendPipeline = build(false, true);
            imageBehindPipeline = build(false, true);
            vkDestroyShaderModule(vk.device, plane, nullptr);
        }
        externalLayout = layoutFor(sizeof(ExternalPush), VK_SHADER_STAGE_FRAGMENT_BIT, materialSetLayout);
        if (VkShaderModule external = module(loadSpirv("external.spv")))
        {
            VkPipelineColorBlendAttachmentState noColor{};
            externalDepthPipeline = buildPipeline(externalLayout, external, "externalVS", "externalPS", sceneFormat, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                                  none, true, false, true, 0.0f, false, false, false, &noColor);
            externalPipeline = buildPipeline(externalLayout, external, "externalVS", "externalPS", format, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, none,
                                             true, true, true);
            vkDestroyShaderModule(vk.device, external, nullptr);
        }

        heavy.wait();
        for (VkShaderModule shader : {mesh, wired, hf, grid, lines})
            if (shader)
                vkDestroyShaderModule(vk.device, shader, nullptr);
        vk.savePipelineCache();
    }

    void destroyPipelines()
    {
        for (VkPipeline* p : {&gridPipeline, &linesPipeline, &overlayPipeline, &overlayTrisPipeline, &meshPipeline, &meshBlendPipeline, &meshWirePipeline,
                              &meshWireBlendPipeline, &meshLeanPipeline, &meshWireLeanPipeline, &meshPlainPipelines[0][0], &meshPlainPipelines[0][1],
                              &meshPlainPipelines[1][0], &meshPlainPipelines[1][1], &aoApplyPipeline, &pointsPipeline, &wirePipeline,
                              &wireXrayPipeline, &wireCoverPipeline, &wireFramePipeline, &wireXrayFramePipeline, &meshDepthPipeline, &heightfieldDepthPipeline, &strandsDepthPipeline, &cloudDepthPipeline, &splatSteadyPipeline, &volumesOverPipeline, &backgroundPipeline, &linesOnTopPipeline, &tris3dPipeline, &linesOverPipeline, &contactPipeline, &prepassPipeline, &gtaoPipeline, &pointsNearestPipeline, &pointsKeepPipeline,
                              &denoisePipeline, &imageOverPipeline, &imageDepthPipeline, &imageBlendPipeline, &imageBehindPipeline, &gridFramePipeline, &externalDepthPipeline, &heightfields.shaded,
                              &heightfields.wire, &heightfields.prepass, &heightfields.shadow,
                              &composeOverPipeline, &postPipeline, &inkIdPipeline, &inkEdgePipeline, &inkDrawPipeline, &inkStrokePipeline, &inkHiddenPipeline, &externalPipeline,
                              &taaPipeline, &composePipeline, &composeSinglePipeline,
                              &bloomDownPipeline, &bloomUpPipeline, &histogramPipeline, &averagePipeline, &shadowPipeline, &rtaoPipeline, &bevelPipeline, &rtShadowPipeline, &strandsPipeline, &cloudPipeline, &cloudTargetPipeline, &edlPipeline, &splatPipeline, &splatDepthPipeline})
            if (*p)
            {
                vkDestroyPipeline(vk.device, *p, nullptr);
                *p = VK_NULL_HANDLE;
            }
        for (VkPipelineLayout* l : {&gridLayout, &linesLayout, &overlayTrisLayout, &meshLayout, &wireLayout, &contactLayout, &aoLayout, &aoApplyLayout, &pointsLayout, &pointsCullLayout, &strandsLayout, &cloudLayout, &edlLayout, &splatLayout,
                                    &imagePlaneLayout, &postLayout, &inkLayout, &externalLayout, &taaLayout, &composeLayout, &bloomLayout,
                                    &exposureLayout, &rtaoLayout, &bevelLayout, &rtShadowLayout})
            if (*l)
            {
                vkDestroyPipelineLayout(vk.device, *l, nullptr);
                *l = VK_NULL_HANDLE;
            }
    }

    // ---------------------------------------------------------------- frame

    static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                        VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess, VkImageAspectFlags aspect,
                        uint32_t mips = 1, uint32_t layers = 1)
    {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = srcStage;
        b.srcAccessMask = srcAccess;
        b.dstStageMask = dstStage;
        b.dstAccessMask = dstAccess;
        b.oldLayout = from;
        b.newLayout = to;
        b.image = image;
        b.subresourceRange = {aspect, 0, mips, 0, layers};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
    }

    /** Switches every viewport to the frame's sample count: rebuilds the pipelines now, the targets on each next frame. */
    void applyMsaa(const FrameState& s)
    {
        auto want = VkSampleCountFlagBits(msaaSamples(true, s.msaaSamples, vk.msaaSupported));
        if (want == vk.msaa)
            return;
        LILA_ZONE();
        vkDeviceWaitIdle(vk.device);
        vk.msaa = want;
        ++msaaGeneration;
        if (pipelineFormat != VK_FORMAT_UNDEFINED)
            createPipelines(pipelineFormat);
        log::info("render: {}x MSAA", int(want));
    }

    /**
     * Mailbox where the surface has it: the display takes the newest finished frame at each vblank, so a camera drag
     * shows within a vblank of the input instead of behind FIFO's queue of older frames, and a view never blocks the
     * render thread (and the other views) waiting for its vblank. Drawing is on demand and held to the frame cap, so
     * the GPU only runs while something changes. VSync asks for FIFO, which always exists.
     */
    VkPresentModeKHR presentMode(VkSurfaceKHR surface, bool vsync)
    {
        uint32_t n = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(vk.physical, surface, &n, nullptr);
        std::vector<VkPresentModeKHR> modes(n);
        vkGetPhysicalDeviceSurfacePresentModesKHR(vk.physical, surface, &n, modes.data());
        bool mailbox = !vsync && std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != modes.end();
        const VkPresentModeKHR mode = mailbox ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
        if (mode != loggedPresentMode)
        {
            loggedPresentMode = mode;
            log::info("render: {} presentation", mailbox ? "mailbox" : "fifo");
        }
        return mode;
    }
    VkPresentModeKHR loggedPresentMode = VK_PRESENT_MODE_MAX_ENUM_KHR;

    /** The display's refresh period, read again each second as windows move between monitors. */
    std::chrono::duration<double> refreshPeriod(Viewport& v)
    {
        if (v.refreshCheck <= std::chrono::steady_clock::now())
        {
            v.refreshInterval = std::chrono::duration<double>(1.0 / refreshHz(v.window));
            v.refreshCheck = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
        return v.refreshInterval;
    }

    /** Under the mutex: the view draws the last submitted frame from now on, handing the one it drew back to the main thread. */
    static void takeLatest(Viewport& v)
    {
        if (v.drawing == v.state)
            return;
        if (v.drawing)
            v.retired.push_back(std::move(v.drawing));
        v.drawing = v.state;
    }

    /** The shortest time between two of the view's frames under its frame cap; zero when uncapped. */
    std::chrono::steady_clock::duration frameInterval(Viewport& v)
    {
        const int cap = v.state ? v.state->frameCap : kFrameCapRefresh;
        const std::chrono::duration<double> d = cap == kFrameCapRefresh ? refreshPeriod(v)
                                                : cap > 0               ? std::chrono::duration<double>(1.0 / cap)
                                                                        : std::chrono::duration<double>(0.0);
        return std::chrono::duration_cast<std::chrono::steady_clock::duration>(d);
    }

    /** Per-frame numbers for a performance trace, from the last frame the GPU finished. */
    void plotFrame(const Renderer::FrameStats& t)
    {
        if (!LILA_PROFILER_CONNECTED())
            return;
        LILA_PLOT("Viewport GPU ms", t.gpuMs);
        LILA_PLOT("Viewport AO GPU ms", t.aoMs);
        LILA_PLOT("Viewport record CPU ms", t.cpuMs);
        LILA_PLOT("Mesh draw calls", int64_t(t.meshDrawCalls));
        LILA_PLOT("Mesh instances", int64_t(t.meshInstances));
        if (vk.memoryBudget)
        {
            VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
            vmaGetHeapBudgets(vk.allocator, budgets);
            const VkPhysicalDeviceMemoryProperties* mem = nullptr;
            vmaGetMemoryProperties(vk.allocator, &mem);
            uint64_t used = 0;
            for (uint32_t h = 0; h < mem->memoryHeapCount; ++h)
                if (mem->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    used += budgets[h].usage;
            LILA_PLOT("VRAM used MB", double(used) / (1024.0 * 1024.0));
        }
    }

    /** With the frame's fence signalled: what its timestamps measured. */
    void readTimings(Viewport& v, Frame& f)
    {
        if (!f.timestamps || !f.timed)
            return;
        f.timed = false;
        uint64_t t[kTimestamps] = {};
        if (vkGetQueryPoolResults(vk.device, f.timestamps, 0, kTimestamps, sizeof(t), t, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return;
        double toMs = double(vk.properties.limits.timestampPeriod) * 1e-6;
        v.timing.gpuMs = double(t[3] - t[0]) * toMs;
        v.timing.aoMs = f.aoTimed ? double(t[2] - t[1]) * toMs : 0.0;
        auto span = [&](bool ran, uint32_t first) { return ran ? double(t[first + 1] - t[first]) * toMs : 0.0; };
        v.timing.reflectionMs = span(f.reflectTimed, kTimeReflect);
        v.timing.flareMs = span(f.flareTimed, kTimeFlare);
        // Depth of field and motion blur share one timed span; it counts as whichever ran, or as depth of field when both did.
        v.timing.dofMs = span(f.dofTimed, kTimeDof);
        v.timing.motionBlurMs = f.dofTimed ? 0.0 : span(f.motionBlurTimed, kTimeDof);
    }

    void timestamp(VkCommandBuffer cmd, Frame& f, uint32_t query)
    {
        if (f.timestamps)
            vkCmdWriteTimestamp2(cmd, query == 0 ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, f.timestamps, query);
    }

    /**
     * True when the frame could not be shown and should be drawn again straight away. latch runs once the frame's
     * fence and swapchain image are in hand, and may swap in a newer state submitted while the thread was blocked.
     */
    bool render(Viewport& v, std::shared_ptr<FrameState>& held, const std::function<void(std::shared_ptr<FrameState>&)>& latch = {})
    {
        LILA_ZONE();

        applyMsaa(*held);
        if (v.msaaGeneration != msaaGeneration)
            v.needsRecreate = true;
        if (v.vsync != held->vsync && !v.offscreen)
        {
            v.vsync = held->vsync;
            v.needsRecreate = true;
        }

        // Not every driver reports a child window's resize through OUT_OF_DATE, so compare against the window itself.
        if (v.swapchain && !v.needsRecreate && !v.offscreen)
        {
            VkSurfaceCapabilitiesKHR caps;
            if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.physical, v.surface, &caps) == VK_SUCCESS && caps.currentExtent.width != UINT32_MAX &&
                (caps.currentExtent.width != v.extent.width || caps.currentExtent.height != v.extent.height))
                v.needsRecreate = true;
        }
        if (v.needsRecreate.exchange(false) && !createSwapchain(v))
        {
            v.needsRecreate = true;
            return false;
        }

        Frame& f = v.frames[v.frameIndex];
        {
            LILA_ZONE_N("Wait for frame in flight");
            vkWaitForFences(vk.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
        }
        f.feedback.collect();
        freeStaging(f);
        readTimings(v, f);
        gpuProfile::collect();
        GpuImage::collectGarbage(vk);

        uint32_t imageIndex = 0;
        VkResult r = VK_SUCCESS;
        if (!v.offscreen)
        {
            LILA_ZONE_N("Acquire swapchain image");
            // A display that paces presents can keep this waiting for a refresh, and a stroke's next dabs with it.
            const bool poll = paint::strokeRecent();
            r = vkAcquireNextImageKHR(vk.device, v.swapchain, poll ? 0 : UINT64_MAX, f.acquired, VK_NULL_HANDLE, &imageIndex);
            if (r == VK_NOT_READY || r == VK_TIMEOUT)
            {
                v.acquireLater = true;
                return false;
            }
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR)
        {
            v.needsRecreate = true;
            return true;
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
        {
            log::error("render: acquire failed ({})", vkResultName(r));
            return false;
        }
        vkResetFences(vk.device, 1, &f.fence);
        // Waiting above can take a whole vblank; draw what the user is doing now, not what they did before it.
        if (latch)
            latch(held);
        FrameState& s = *held;
        if (s.cameraRelative && glm::length(s.eye) > kRebaseBeyond)
            rebaseOnEye(s);
        // A state drawn again while the path tracer converges gets back the scene it handed over last time.
        if (s.pathTraceHandOver)
        {
            const FrameState::HandedOver& h = *s.pathTraceHandOver;
            s.meshes = h.meshes;
            s.envBackground = h.envBackground;
            s.ambientOcclusion = h.ambientOcclusion;
            s.kuwahara = h.kuwahara;
            s.ink.on = h.ink;
            s.groundShadow = h.groundShadow;
            s.externalScene = false;
            s.externalColor = s.externalDepth = nullptr;
            s.pathTraceHandOver.reset();
        }
        if (s.externalScene)
            handOverScene(s);

        if (s.atlas && s.atlas.get() != uploadedAtlas)
            uploadAtlas(s.atlas);

        // One buffer per frame: lines, linesOnTop, tris3d, overlay and linesXray share the GpuLineVertex stride, overlayTris follow.
        const std::vector<LineVertex>* lineSets[] = {&s.lines, &s.linesOnTop, &s.tris3d, &s.overlay, &s.linesXray, &s.selectedEdges, &s.seamLines,
                                                     &s.symmetryLines, &s.highlightEdges, &s.curveHalo, &s.curveLines, &s.curveHaloBold, &s.curveLinesBold,
                                                     &s.inkStrokes, &s.inkHidden};
        constexpr int kInkStrokeSet = 13;
        constexpr int kLineSets = int(std::size(lineSets));
        // Debug drawing follows the fixed sets: each line batch, then its triangles.
        const size_t debugBatches = s.debugLines ? s.debugLines->size() : 0;
        auto debugVerts = [&](size_t i) { return i < debugBatches ? &(*s.debugLines)[i].vertices : s.debugTris.get(); };
        std::vector<size_t> wanted;
        for (const std::vector<LineVertex>* set : lineSets)
            wanted.push_back(set->size() * sizeof(GpuLineVertex));
        for (size_t i = 0; i <= debugBatches; ++i)
            wanted.push_back(debugVerts(i) ? debugVerts(i)->size() * sizeof(GpuLineVertex) : 0);
        wanted.push_back(s.overlayTris.size() * sizeof(OverlayVertex));
        const std::vector<size_t> fitted = fitLineBudget(wanted, kMaxLineBytes);

        size_t lineBytes = 0;
        // Six vertices are both whole lines and whole triangles, so a cut set never ends partway through either.
        auto place = [&](size_t set, uint32_t& first, uint32_t& count) {
            const size_t verts = fitted[set] / sizeof(GpuLineVertex);
            first = uint32_t(lineBytes / sizeof(GpuLineVertex));
            count = uint32_t(fitted[set] == wanted[set] ? verts : verts / 6 * 6);
            lineBytes += count * sizeof(GpuLineVertex);
        };
        uint32_t lineFirst[kLineSets], lineCount[kLineSets];
        for (int i = 0; i < kLineSets; ++i)
            place(size_t(i), lineFirst[i], lineCount[i]);
        std::vector<uint32_t> debugFirst(debugBatches + 1), debugCount(debugBatches + 1);
        for (size_t i = 0; i <= debugBatches; ++i)
            place(size_t(kLineSets) + i, debugFirst[i], debugCount[i]);
        size_t trisDrawn = fitted.back() / sizeof(OverlayVertex) / 3 * 3;
        const size_t trisBytes = trisDrawn * sizeof(OverlayVertex);

        std::string linesNote;
        if (fitted != wanted)
        {
            const size_t all = std::accumulate(wanted.begin(), wanted.end(), size_t(0));
            linesNote = std::format("Partly hidden, {} MB over", std::max<size_t>(1, (all - kMaxLineBytes) >> 20));
            reportLines(std::format("{} MB of lines and overlay in one frame, more than {} MB. The largest sets are cut short", all >> 20, kMaxLineBytes >> 20));
        }
        else
            reportLines({});
        const bool linesOk = !(lineBytes + trisBytes) || ensureLines(f, lineBytes + trisBytes);
        if (!linesOk)
        {
            trisDrawn = 0;
            linesNote = "Hidden, out of memory";
        }
        v.timing.linesNote = std::move(linesNote);
        if (linesOk && lineBytes + trisBytes)
        {
            GpuLineVertex* mapped = static_cast<GpuLineVertex*>(f.linesMapped);
            const glm::dmat4 clipViewProj = s.proj * s.view;
            const glm::vec3 behind(s.eye + glm::dvec3(s.view[0][2], s.view[1][2], s.view[2][2]));
            for (int i = 0; i < kLineSets; ++i)
            {
                // Overlay is already in NDC; every other set is world-space, and all but tris3d (triangles) are line lists.
                writeLineVertices(lineSets[i]->data(), mapped + lineFirst[i], lineCount[i], i == 3 ? nullptr : &s.renderOrigin);
                if (i != 2 && i != 3 && i < kInkStrokeSet)
                    clipLineList(lineSets[i]->data(), mapped + lineFirst[i], lineCount[i], clipViewProj, s.renderOrigin, behind);
                // Strokes draw into the scene target, which stores colours compressed and before the tonemap.
                if (i >= kInkStrokeSet)
                    for (GpuLineVertex* vtx = mapped + lineFirst[i]; vtx != mapped + lineFirst[i] + lineCount[i]; ++vtx)
                        vtx->color = glm::vec4(sceneFromDisplay(glm::vec3(vtx->color), s.gamma), vtx->color.a);
            }
            for (size_t i = 0; i <= debugBatches; ++i)
                if (const std::vector<LineVertex>* verts = debugVerts(i))
                {
                    writeLineVertices(verts->data(), mapped + debugFirst[i], debugCount[i], &s.renderOrigin);
                    if (i < debugBatches)
                        clipLineList(verts->data(), mapped + debugFirst[i], debugCount[i], clipViewProj, s.renderOrigin, behind);
                }
            std::memcpy(static_cast<char*>(f.linesMapped) + lineBytes, s.overlayTris.data(), trisBytes);
        }

        if (!f.pool)
            createCommands(f);
        VkCommandBuffer cmd = f.cmd;
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        cullCmd = VK_NULL_HANDLE;
        const auto cpuStart = std::chrono::steady_clock::now();
        if (f.timestamps)
        {
            vkCmdResetQueryPool(cmd, f.timestamps, 0, kTimestamps);
            timestamp(cmd, f, 0);
            f.timed = true;
        }
        gpuProfile::Sections gpuFrame(cmd), gpuPass(cmd);
        LILA_GPU_SECTION(gpuFrame, "Viewport frame");
        LILA_GPU_SECTION(gpuPass, "Uploads");
        ++frameCounter;
        const bool shaderWire = shaderWireFor(s);
        const bool sameMeshes = !v.offscreen && v.keptShaderWire == shaderWire && (s.meshes.sameList(v.keptMeshes) || sameDraws(s.meshes.list(), v.keptMeshes.list()));
        if (!sameMeshes && !v.offscreen)
        {
            LILA_ZONE_N("Keep mesh draws");
            v.keptMeshes = s.meshes;
            v.keptShaderWire = shaderWire;
            v.keptMapsValid = false;
            v.keptContactsValid = false;
            v.keptDynamic.clear();
            for (size_t i = 0; i < s.meshes.size(); ++i)
                if (liveSource(s.meshes[i]))
                    v.keptDynamic.push_back(uint32_t(i));
        }
        prepareTextures(cmd, f, s, v.offscreen ? nullptr : &v, v.extent.height);
        if (frameUsesVt && frameTableAddress && f.feedback.begin(vk, cmd, int(v.extent.width), int(v.extent.height), frameCounter))
        {
            const std::array<uint32_t, vt::kTableHeaderWords> header = f.feedback.header();
            std::memcpy(f.table.mapped, header.data(), sizeof(header));
            vmaFlushAllocation(vk.allocator, f.table.alloc, 0, sizeof(header));
        }
        else if (f.feedback.active())
            f.feedback.destroy(vk);
        prepareMeshes(cmd, f, s, sameMeshes);
        patchGrunge(f);
        prepareDisplacement(cmd, f, s);
        prepareDynamicMeshes(cmd, f, s, sameMeshes ? &v.keptDynamic : nullptr);
        writeInstances(f, s, v.offscreen ? nullptr : &v.keptBatches, sameMeshes);
        prepareAtmosphere(f, s);
        prepareVolumes(f, v, s);
        writeLights(f, s);
        recordAerial(cmd, f, s);
        prepareHeightfields(cmd, f, s, v.extent.height);
        prepareRecords(v, s, sameMeshes);
        bool pathTraceMore = false;
        v.timing.pathSamples = 0;
        v.pathTraced = recordPathTrace(cmd, f, v, s, pathTraceMore);
        frameMeshDraws = frameMeshInstances = 0;

        glm::dmat4 viewProj = s.proj * s.view;
        glm::mat4 vpF(viewProj);
        cullPoints(cmd, f, s, vpF, v.extent);
        const bool msaa = v.color.image != VK_NULL_HANDLE;
        // Temporal antialiasing: the scene draws with a sub-pixel jitter and blends into its history, while lines and
        // overlays draw over the result with the plain projection. An external renderer's image has no jitter to resolve.
        const bool taa = (s.taa || s.accumulateOnly) && taaPipeline && v.history[0].image && v.taaSets[0][0] && !s.externalScene;
        const bool unchanged = v.renderingSerial == v.drawnSerial;
        v.drawnSerial = v.renderingSerial;
        const bool sameCamera = v.historyValid && s.view == v.prevView && s.proj == v.prevProj && s.renderOrigin == v.prevOrigin;
        float taaWeight = 1.0f;
        bool taaClip = false;
        const bool taaReset = !v.historyValid;
        if (!taa)
            v.accumulated = 0;
        else if (taaReset)
        {
            v.accumulated = 1;
            v.jitterIndex = 0;
        }
        else if (s.accumulateOnly || (unchanged && sameCamera && v.uploadEpoch == uploadEpoch))
            // Holding still: a plain average of every jittered frame since, converging on a supersampled image.
            taaWeight = 1.0f / float(++v.accumulated);
        else
        {
            taaWeight = 0.1f;
            taaClip = true;
            v.accumulated = 2;
        }
        v.uploadEpoch = uploadEpoch;
        v.wantsMore = (taa && v.accumulated < uint32_t(std::max(s.accumulate, 1))) || pathTraceMore || streamingBusy();
        glm::dmat4 sceneViewProj = viewProj;
        if (taa)
        {
            const glm::vec2 o = jitterOffset(v.jitterIndex);
            v.jitterIndex = v.jitterIndex % 1023 + 1;
            glm::dmat4 jitter(1.0);
            jitter[3][0] = 2.0 * o.x / double(v.extent.width);
            jitter[3][1] = 2.0 * o.y / double(v.extent.height);
            sceneViewProj = jitter * viewProj;
            // A live view gathering its depth of field keeps one lens point; stills and renders average the aperture.
            if (s.lensRadius > 0.0f && s.focusDistance > 0.0f && s.proj[3][3] == 0.0 && (!s.viewportDof || s.accumulateOnly))
            {
                // Look from a point of the aperture, sheared so the focus plane stays where it was: x' = x - l (1 - depth / focus).
                // An anamorphic lens's aperture is taller than wide by its squeeze, so its bokeh is too.
                const glm::vec2 l = apertureSample(v.jitterIndex, s.apertureBlades, s.apertureRotation) * s.lensRadius *
                                    glm::vec2(1.0f / std::max(s.anamorphicSqueeze, 1.0f), 1.0f);
                glm::dmat4 lens(1.0);
                lens[2][0] = -double(l.x) / double(s.focusDistance);
                lens[2][1] = -double(l.y) / double(s.focusDistance);
                lens[3][0] = -double(l.x);
                lens[3][1] = -double(l.y);
                sceneViewProj = jitter * s.proj * lens * s.view;
            }
        }
        const glm::mat4 vpScene(sceneViewProj);

        // Decided as a stroke starts and kept for all of it, so the view doesn't flicker between the two.
        constexpr double kSlowFrameMs = 10.0;
        const bool stroke = !v.offscreen && paint::strokeRecent();
        if (stroke != std::exchange(v.strokeSeen, stroke))
            v.easing = stroke && v.timing.gpuMs > kSlowFrameMs;
        bool ao = !v.easing && s.ambientOcclusion && s.aoIntensity > 0.0f && prepassPipeline && gtaoPipeline && denoisePipeline && v.gtaoSet && v.denoiseSet &&
                  v.aoSampleSet && anyShaded(s) && !s.xray;
        const bool post = s.kuwahara && postPipeline && composeSinglePipeline && v.postSet && v.postColor.view;
        const bool ink = inkWanted(s) && v.inkSet && v.aoDepth.view;
        // Fast AO comes from the main pass's own depth after the meshes; ink reads the prepass, so it keeps it.
        const bool aoFast = ao && s.aoFast && !ink && aoApplyPipeline;
        f.aoTimed = ao && !aoFast;
        const bool bevel = vk.rayQuery && bevelPipeline && rtaoSetLayout && !s.xray && !s.externalScene && anyBevel(s);
        const bool rtShadow = !frameRtLights.empty() && rtaoSetLayout && !s.xray && !s.externalScene && anyShaded(s);
        // Reflections stand in for the environment's, so they only have a surface to land on under environment light.
        const bool reflectWanted = !v.easing && s.reflections != FrameState::Reflections::Off;
        const bool envLit = s.lighting == FrameState::Lighting::Environment && envLoaded;
        const bool reflect = reflectWanted && envLit && reflectSetLayout && prepassPipeline && !vk.basic && !s.xray && !s.externalScene && anyShaded(s);
        const bool volumes = frameVolumeOut != 0;
        InkPush inkPush;
        const bool prepass =
            (ao && !aoFast) || ink || bevel || rtShadow || reflect || volumes;
        timestamp(cmd, f, 1);
        LILA_GPU_SECTION(gpuPass, "Shadow maps");
        recordShadows(cmd, s);
        const auto aoStart = std::chrono::steady_clock::now();
        frameBevel = false;
        frameRtShadow = false;
        frameReflect = false;
        int reflectMode = 0;
        std::string reflectNote;
        if (reflectWanted && !envLit)
            reflectNote = "Reflections need environment lighting";
        else if (reflectWanted && vk.basic)
            reflectNote = "Reflections are off in the Basic renderer";
        if (prepass)
        {
            LILA_GPU_SECTION(gpuPass, "Prepass and AO");
            recordAo(cmd, f, v, s, vpScene, ao && !aoFast);
            if (ink)
            {
                LILA_GPU_SECTION(gpuPass, "Ink");
                ensureInkImages(v);
                prepareInk(f, s, sceneViewProj, v.extent, inkPush);
                recordInk(cmd, f, v, s, vpScene, inkPush);
            }
            if (volumes)
                recordVolumes(cmd, v, s, sceneViewProj);
            if (bevel)
                frameBevel = recordBevel(cmd, f, v, s, vpScene);
            if (rtShadow)
                frameRtShadow = recordRtShadow(cmd, f, v, s, vpScene);
            timestamp(cmd, f, kTimeReflect);
            if (reflect)
            {
                LILA_GPU_SECTION(gpuPass, "Reflections");
                const float reflectWeight = !taa ? 0.3f : taaReset ? 1.0f : std::max(taaWeight, taaClip ? 0.2f : 1.0f / 64.0f);
                reflectMode = recordReflections(cmd, f, v, s, vpScene, reflectWeight, !taa || taaClip, reflectNote);
                frameReflect = reflectMode > 0;
                f.reflectTimed = frameReflect;
            }
            timestamp(cmd, f, kTimeReflect + 1);
            // The traced passes come with the AO set: unoccluded when AO itself is off.
            if ((frameBevel || frameRtShadow || frameReflect) && !(ao && !aoFast))
                clearAo(cmd, v);
        }
        else
        {
            timestamp(cmd, f, kTimeReflect);
            timestamp(cmd, f, kTimeReflect + 1);
            f.reflectTimed = false;
        }
        if (!frameReflect)
            v.reflectHistoryValid = false;
        v.timing.reflections = reflectMode;
        v.timing.reflectionNote = std::move(reflectNote);
        if (frameLightAddress)
        {
            auto* header = static_cast<GpuFrame*>(f.lights.mapped);
            header->reflection = glm::vec4(frameReflect ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);
            framePlain = framePlain && !frameReflect;
            vmaFlushAllocation(vk.allocator, f.lights.alloc, 0, sizeof(GpuFrame));
        }
        // The mesh shader reads the traced shadow only when the pass ran; otherwise that light keeps no shadow this frame.
        if (frameLightAddress && !frameRtLights.empty())
        {
            auto* header = static_cast<GpuFrame*>(f.lights.mapped);
            for (size_t c = 0; c < 4; ++c)
                header->shadowing[int(c)] = frameRtShadow && c < frameRtLights.size() ? float(frameRtLights[c]) : 0.0f;
            vmaFlushAllocation(vk.allocator, f.lights.alloc, 0, sizeof(GpuFrame));
        }
        v.timing.aoCpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - aoStart).count();
        timestamp(cmd, f, 2);
        LILA_GPU_SECTION(gpuPass, "Scene");

        constexpr auto colorStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto colorWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto depthAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        constexpr auto computeStage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragmentStage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto sampledRead = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        barrier(cmd, v.images[imageIndex], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colorStage, 0, colorStage,
                colorWrite, VK_IMAGE_ASPECT_COLOR_BIT);
        // Eye-dome lighting: the clouds first into their own target, which the scene pass then shades from.
        const bool edl = edlPipeline && cloudTargetPipeline && v.cloudColor.image &&
                         std::ranges::any_of(s.pointClouds, [](const PointCloudDraw& d) { return d.edl > 0.0f && !d.chunks.empty(); });
        if (edl)
            recordCloudTarget(cmd, f, v, s, sceneViewProj);
        if (v.color.image)
            barrier(cmd, v.color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colorStage, colorWrite, colorStage,
                    colorWrite, VK_IMAGE_ASPECT_COLOR_BIT);
        barrier(cmd, v.depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, depthStage, depthAccess, depthStage,
                depthAccess, VK_IMAGE_ASPECT_DEPTH_BIT);
        if (post)
            barrier(cmd, v.postColor.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colorStage | fragmentStage, 0,
                    colorStage, colorWrite, VK_IMAGE_ASPECT_COLOR_BIT);
        if (msaa)
        {
            barrier(cmd, v.sceneMs.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colorStage, colorWrite, colorStage,
                    colorWrite, VK_IMAGE_ASPECT_COLOR_BIT);
            barrier(cmd, v.sceneDepth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, computeStage, 0,
                    depthStage | colorStage, depthAccess | colorWrite, VK_IMAGE_ASPECT_DEPTH_BIT);
        }
        barrier(cmd, v.scene.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, computeStage | fragmentStage, 0, colorStage,
                colorWrite, VK_IMAGE_ASPECT_COLOR_BIT);

        // An external image goes under the scene in the frame pass, so the scene keeps clear where it draws nothing.
        const bool clearScene = s.transparentBackground || s.externalScene;
        const glm::vec3 bg = clearScene ? glm::vec3(0.0f) : sceneFromDisplay(srgbToLinear(s.background), s.gamma);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = msaa ? v.sceneMs.view : v.scene.view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = msaa ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color = {{bg.r, bg.g, bg.b, clearScene ? 0.0f : 1.0f}};
        if (msaa)
        {
            color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            color.resolveImageView = v.scene.view;
            color.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        // The depth stays for the lines and overlays drawn after the compose pass; its first sample feeds the TAA.
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth.imageView = v.depth.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil = {0.0f, 0}; // reversed-Z
        if (msaa)
        {
            depth.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            depth.resolveImageView = v.sceneDepth.view;
            depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        }
        // Fast AO ends the pass after the meshes and picks it up again with these once the AO is applied.
        VkRenderingAttachmentInfo resumeColor = color, resumeDepth = depth;
        if (aoFast)
        {
            resumeColor.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            resumeDepth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            color.resolveMode = VK_RESOLVE_MODE_NONE;
            color.resolveImageView = VK_NULL_HANDLE;
            barrier(cmd, v.aoDepth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, computeStage | fragmentStage, 0,
                    depthStage | colorStage, depthAccess | colorWrite, VK_IMAGE_ASPECT_DEPTH_BIT);
            if (msaa)
                depth.resolveImageView = v.aoDepth.view;
            else
                depth.imageView = resumeDepth.imageView = v.aoDepth.view;
        }

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, v.extent};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        ri.pDepthAttachment = &depth;
        // Many sections record on worker threads: the pass suspends around them, see drawMeshes.
        const bool sceneChunks = !s.xray && meshPipeline && !s.meshes.empty() && chunked();
        if (sceneChunks)
            ri.flags = VK_RENDERING_SUSPENDING_BIT;
        vkCmdBeginRendering(cmd, &ri);

        VkViewport viewport{0, 0, float(v.extent.width), float(v.extent.height), 0, 1};
        VkRect2D scissor{{0, 0}, v.extent};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        if (backgroundPipeline && envLoaded && s.envBackground && !s.transparentBackground)
        {
            MeshPush p{};
            p.viewProj = glm::mat4(glm::inverse(sceneViewProj));
            p.base = glm::vec4(std::clamp(s.envBlur, 0.0f, 1.0f) * envMaxLod, std::clamp(s.envSaturation, 0.0f, 1.0f),
                               s.envBackgroundExposure, 0.0f);
            p.params = glm::vec4(s.exposure, s.zUp ? 1.0f : 0.0f, 0.0f, 1.0f);
            p.env = envParams(s);
            p.gamma = s.gamma;
            p.lights = frameLightAddress;
            p.lightCount = frameLightCount;
            p.eye = glm::vec4(glm::vec3(s.eye), 1.0f);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, backgroundPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
            vkCmdPushConstants(cmd, meshLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }
        else if (volumesOverPipeline && frameVolumeOut && frameLightAddress)
        {
            MeshPush p{};
            p.params = glm::vec4(s.exposure, 0.0f, 0.0f, 1.0f);
            p.gamma = s.gamma;
            p.lights = frameLightAddress;
            p.lightCount = frameLightCount;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, volumesOverPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
            vkCmdPushConstants(cmd, meshLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }

        if (s.externalScene)
            drawExternal(cmd, s, externalDepthPipeline);
        // Grid next: it writes no depth, so anything on the ground plane draws over it. An external image or temporal AA
        // draws it in the frame pass instead, against the scene's depth.
        if (gridPipeline && s.grid && !s.externalScene && !wiresAfterTaa(s))
        {
            GridPush gp{};
            gp.volumes = frameVolumeOut;
            gp.volumeWidth = frameVolumeWidth;
            gp.volumeHeight = frameVolumeHeight;
            gp.viewProj = vpScene;
            gp.invViewProj = glm::mat4(glm::inverse(sceneViewProj));
            gp.eye = glm::vec4(glm::vec3(s.eye), 1.0f);
            gp.params = glm::vec4(s.gridSpacing, float(s.gridMajorEvery), s.zUp ? 1.0f : 0.0f, s.gamma);
            gp.color = glm::vec4(s.gridColor, 1.0f);
            gp.axisX = glm::vec4(s.gridAxisX, 1.0f);
            gp.axisZ = glm::vec4(s.gridAxisZ, 1.0f);
            gp.origin = glm::vec4(glm::vec3(s.gridOrigin), 0.0f);
            gp.offset = gridOffset(s);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gridPipeline);
            vkCmdPushConstants(cmd, gridLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(GridPush), &gp);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        }

        drawContactShadows(cmd, s, vpScene, v.offscreen ? nullptr : &v);
        const bool aoSet = (ao && !aoFast) || frameBevel || frameRtShadow || frameReflect;
        drawHeightfields(cmd, s, vpScene, aoSet ? v.aoSampleSet : whiteAoSet);
        drawMeshes(cmd, s, vpScene, aoSet ? v.aoSampleSet : whiteAoSet, v.extent.height,
                   sceneChunks ? &f : nullptr, &ri);
        drawStrands(cmd, s, vpScene, v.extent.height, strandsPipeline);
        if (edl)
            drawEdl(cmd, v, s);
        else
            drawClouds(cmd, f, s, sceneViewProj, cloudPipeline);
        drawSplats(cmd, s, sceneViewProj, v.extent);
        if (ink)
            drawInk(cmd, v, inkPush);
        // Hidden strokes first: the ones in front then cover them where both reach.
        for (const auto& [set, pipeline] : {std::pair{kInkStrokeSet + 1, inkHiddenPipeline}, std::pair{kInkStrokeSet, inkStrokePipeline}})
        {
            if (!linesOk || !pipeline || !lineCount[set] || s.xray)
                continue;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            const LinesPush lp{vpScene, depthPull(s.proj, v.extent.height, s.inkStrokePull)};
            vkCmdPushConstants(cmd, linesLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(lp), &lp);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &f.lines, &offset);
            vkCmdDraw(cmd, lineCount[set], 1, lineFirst[set], 0);
        }
        if (aoFast)
        {
            vkCmdEndRendering(cmd);
            recordFastAo(cmd, v, s);
            if (!msaa)
                barrier(cmd, v.aoDepth.image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                        computeStage, 0, depthStage, depthAccess, VK_IMAGE_ASPECT_DEPTH_BIT);
            ri.pColorAttachments = &resumeColor;
            ri.pDepthAttachment = &resumeDepth;
            vkCmdBeginRendering(cmd, &ri);
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            applyAo(cmd, v);
        }
        vkCmdEndRendering(cmd);

        // The scene becomes the compose pass's input, through the temporal history when that is on.
        LILA_GPU_SECTION(gpuPass, "Temporal AA and post");
        const bool depthIsAo = !msaa && aoFast;
        const VkImage frameDepth = depthIsAo ? v.aoDepth.image : v.depth.image;
        const VkImageView frameDepthView = depthIsAo ? v.aoDepth.view : v.depth.view;
        barrier(cmd, v.scene.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, colorStage, colorWrite,
                computeStage | fragmentStage, sampledRead, VK_IMAGE_ASPECT_COLOR_BIT);
        VkDescriptorSet composeSet = v.composeSets[0];
        int composeInput = 0;
        if (taa)
        {
            const VkImage taaDepth = msaa ? v.sceneDepth.image : frameDepth;
            const int out = v.historyIndex ^ 1;
            barrier(cmd, taaDepth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depthStage | colorStage,
                    depthAccess | colorWrite, computeStage, sampledRead, VK_IMAGE_ASPECT_DEPTH_BIT);
            barrier(cmd, v.history[out].image, v.historyValid ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                    computeStage | fragmentStage, sampledRead, computeStage, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            if (!v.historyValid)
                barrier(cmd, v.history[out ^ 1].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, computeStage, 0, computeStage, sampledRead,
                        VK_IMAGE_ASPECT_COLOR_BIT);
            TaaPush tp;
            tp.invViewProj = glm::mat4(glm::inverse(viewProj));
            // Last frame's view-projection, moved into this frame's camera-relative space by the eye's travel.
            tp.prevViewProj = glm::mat4(v.prevViewProj * glm::translate(glm::dmat4(1.0), s.renderOrigin - v.prevOrigin));
            tp.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
            tp.params = glm::vec4(taaWeight, taaClip ? 1.0f : 0.0f, taaReset ? 1.0f : 0.0f, s.accumulateOnly ? 1.0f : 0.0f);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, taaPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, taaLayout, 0, 1, &v.taaSets[out][depthIsAo ? 1 : 0], 0, nullptr);
            vkCmdPushConstants(cmd, taaLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tp), &tp);
            vkCmdDispatch(cmd, (v.extent.width + 7) / 8, (v.extent.height + 7) / 8, 1);
            barrier(cmd, v.history[out].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, computeStage, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    fragmentStage | computeStage, sampledRead, VK_IMAGE_ASPECT_COLOR_BIT);
            if (taaDepth == frameDepth)
                barrier(cmd, frameDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, computeStage, 0,
                        depthStage, depthAccess, VK_IMAGE_ASPECT_DEPTH_BIT);
            v.historyIndex = out;
            v.historyValid = true;
            composeSet = v.composeSets[1 + out];
            composeInput = 1 + out;
        }
        else
            v.historyValid = false;
        if (!taa || msaa)
            barrier(cmd, frameDepth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, depthStage, depthAccess,
                    depthStage, depthAccess, VK_IMAGE_ASPECT_DEPTH_BIT);
        v.prevViewProj = viewProj;
        v.prevView = s.view;
        v.prevProj = s.proj;
        v.prevOrigin = s.renderOrigin;
        // Next frame's screen space reflections read this frame's picture from where the compose pass does, before any blur.
        v.lastComposeInput = s.externalScene ? -1 : composeInput;
        v.prevExposure = s.exposure;
        timestamp(cmd, f, kTimeDof);
        f.dofTimed = f.motionBlurTimed = false;
        {
            LILA_GPU_SECTION(gpuPass, "Depth of field and motion blur");
            const int filmInput = recordFilm(cmd, f, v, s, composeInput, depthIsAo, taa && msaa);
            if (filmInput != composeInput)
            {
                composeInput = filmInput;
                composeSet = v.composeSets[filmInput];
            }
        }
        timestamp(cmd, f, kTimeDof + 1);
        v.filmPrevViewProj = s.proj * s.view;
        v.filmPrevOrigin = s.renderOrigin;
        v.filmPrevValid = true;
        PostResult postResult = recordPostStack(cmd, f, v, s, composeInput);
        timestamp(cmd, f, kTimeFlare);
        {
            LILA_GPU_SECTION(gpuPass, "Lens flare");
            // TAA left the multisampled scene's resolved depth read-only; every other depth is still an attachment.
            const bool depthReadOnly = taa && msaa;
            postResult.flare = recordFlare(cmd, f, v, s, composeInput, depthIsAo, depthReadOnly);
            f.flareTimed = postResult.flare;
        }
        timestamp(cmd, f, kTimeFlare + 1);
        postResult.dirt = updateDirt(cmd, f, v, s);

        // The single-sample depth as the frame pass leaves it, for a render's depth readback.
        v.frameDepthImage = msaa ? v.sceneDepth.image : frameDepth;
        v.frameDepthLayout = msaa && taa ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        if (taa && wiresAfterTaa(s) && sceneViewProj != viewProj)
        {
            LILA_GPU_SECTION(gpuPass, "Steady depth");
            recordSteadyDepth(cmd, f, s, viewProj, v.extent, frameDepth, frameDepthView);
        }
        // The frame: the composed scene, then lines and overlays depth tested against the scene's depth.
        LILA_GPU_SECTION(gpuPass, "Compose and overlays");
        VkRenderingAttachmentInfo frameColor{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        frameColor.imageView = msaa ? v.color.view : v.views[imageIndex];
        frameColor.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        // The composed scene covers every pixel, but an external image leaves those its renderer drew nothing in.
        frameColor.loadOp = s.externalScene ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        const glm::vec3 frameBg = srgbToLinear(s.background);
        frameColor.clearValue.color = {{frameBg.r, frameBg.g, frameBg.b, 1.0f}};
        frameColor.storeOp = msaa ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        if (msaa)
        {
            frameColor.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            frameColor.resolveImageView = v.views[imageIndex];
            frameColor.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        VkRenderingAttachmentInfo overlayDepth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        overlayDepth.imageView = frameDepthView;
        overlayDepth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        overlayDepth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        overlayDepth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ri.pColorAttachments = &frameColor;
        ri.pDepthAttachment = &overlayDepth;
        const ComposeParams composeValues = composeParams(v, s, postResult);
        ComposePush composePush;
        try
        {
            if (f.composeParams.size < sizeof(ComposeParams))
                f.composeParams = compute::makeBuffer(vk, sizeof(ComposeParams), 0, compute::Host::Write);
            std::memcpy(f.composeParams.mapped, &composeValues, sizeof(composeValues));
            vmaFlushAllocation(vk.allocator, f.composeParams.alloc, 0, VK_WHOLE_SIZE);
            composePush.params = f.composeParams.address;
        }
        catch (const std::exception& e)
        {
            log::error("render: {}", e.what());
        }
        auto drawCompose = [&](VkPipeline pipeline) {
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, composeLayout, 0, 1, &composeSet, 0, nullptr);
            vkCmdPushConstants(cmd, composeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(composePush), &composePush);
            vkCmdDraw(cmd, 3, 1, 0, 0);
        };
        if (post)
        {
            // The painterly filter reads the composed scene, single-sampled, and writes the frame.
            VkRenderingAttachmentInfo postTarget{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            postTarget.imageView = v.postColor.view;
            postTarget.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            postTarget.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            postTarget.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo pri = ri;
            pri.pColorAttachments = &postTarget;
            pri.pDepthAttachment = nullptr;
            vkCmdBeginRendering(cmd, &pri);
            drawCompose(composeSinglePipeline);
            vkCmdEndRendering(cmd);
            barrier(cmd, v.postColor.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, colorStage, colorWrite,
                    fragmentStage, sampledRead, VK_IMAGE_ASPECT_COLOR_BIT);
            vkCmdBeginRendering(cmd, &ri);
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            recordPost(cmd, v, s);
        }
        else
        {
            vkCmdBeginRendering(cmd, &ri);
            if (s.externalScene)
                drawUnderScene(cmd, s, vpF);
            drawCompose(s.externalScene && composeOverPipeline ? composeOverPipeline : composePipeline);
        }
        if (wiresAfterTaa(s))
        {
            // The depth buffer carries this frame's jitter: sinking the grid a pixel's slope keeps ground-plane surfaces over it.
            drawFrameGrid(cmd, s, vpF, 1.0f);
            drawWires(cmd, s, vpF, v.extent.height, true);
        }
        drawOverScene(cmd, s, vpF);

        if (linesOk && linesPipeline && !s.lines.empty())
        {
            const LinesPush lp{vpF};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linesPipeline);
            vkCmdPushConstants(cmd, linesLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(lp), &lp);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &f.lines, &offset);
            vkCmdDraw(cmd, lineCount[0], 1, lineFirst[0], 0);
        }

        // Selected edges draw between the other on-top lines and tris3d, so hover ribbons stay over them.
        struct Biased
        {
            VkPipeline pipeline;
            int set;
            float width;
        };
        const Biased biased[] = {{linesOnTopPipeline, 9, s.curveHaloWidth},     {linesOnTopPipeline, 10, s.curveWidth},
                                 {linesOnTopPipeline, 11, s.curveHaloBoldWidth}, {linesOnTopPipeline, 12, s.curveBoldWidth},
                                 {linesOnTopPipeline, 1, 1.0f}, {linesOnTopPipeline, 8, s.highlightEdgeWidth}, {linesOnTopPipeline, 6, s.seamLineWidth},
                                 {linesOnTopPipeline, 7, s.symmetryLineWidth}, {linesOnTopPipeline, 5, s.selectedEdgeWidth},
                                 {tris3dPipeline, 2, 0.0f}};
        drawPoints(cmd, f, s, vpF, v.extent.height);
        for (const Biased& b : biased)
        {
            if (!linesOk || !b.pipeline || !lineCount[b.set])
                continue;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, b.pipeline);
            if (b.width > 0.0f)
                vkCmdSetLineWidth(cmd, lineWidth(b.width));
            const LinesPush lp{vpF, depthPull(s.proj, v.extent.height, kLinePullPixels + 0.5 * lineWidth(std::max(b.width, 1.0f)))};
            vkCmdPushConstants(cmd, linesLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(lp), &lp);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &f.lines, &offset);
            vkCmdDraw(cmd, lineCount[b.set], 1, lineFirst[b.set], 0);
        }

        // Debug drawing: depth-tested lines and triangles here, the on-top lines over the x-ray joints.
        auto drawDebugLines = [&](bool onTop) {
            for (size_t i = 0; i < debugBatches; ++i)
            {
                const LineBatch& batch = (*s.debugLines)[i];
                VkPipeline pipeline = onTop ? linesOverPipeline : linesOnTopPipeline;
                if (!linesOk || batch.onTop != onTop || batch.vertices.empty() || !pipeline)
                    continue;
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                vkCmdSetLineWidth(cmd, lineWidth(batch.width));
                const LinesPush lp{vpF, onTop ? glm::vec4(1.0f, 0.0f, 0.0f, 0.0f)
                                              : depthPull(s.proj, v.extent.height, kLinePullPixels + 0.5 * lineWidth(batch.width))};
                vkCmdPushConstants(cmd, linesLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(lp), &lp);
                VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &f.lines, &offset);
                vkCmdDraw(cmd, debugCount[i], 1, debugFirst[i], 0);
            }
        };
        if (linesOk && s.debugTris && !s.debugTris->empty() && tris3dPipeline)
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tris3dPipeline);
            const LinesPush lp{vpF, depthPull(s.proj, v.extent.height, kLinePullPixels)};
            vkCmdPushConstants(cmd, linesLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(lp), &lp);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &f.lines, &offset);
            vkCmdDraw(cmd, debugCount[debugBatches], 1, debugFirst[debugBatches], 0);
        }
        drawDebugLines(false);

        if (linesOk && overlayPipeline && !s.linesXray.empty())
        {
            const LinesPush lp{vpF};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlayPipeline);
            vkCmdPushConstants(cmd, linesLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(lp), &lp);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &f.lines, &offset);
            vkCmdDraw(cmd, lineCount[4], 1, lineFirst[4], 0);
        }
        drawDebugLines(true);

        if (linesOk && overlayPipeline && !s.overlay.empty())
        {
            const LinesPush lp{glm::mat4(1.0f)};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlayPipeline);
            vkCmdPushConstants(cmd, linesLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(lp), &lp);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &f.lines, &offset);
            vkCmdDraw(cmd, lineCount[3], 1, lineFirst[3], 0);
        }

        if (overlayTrisPipeline && trisDrawn)
        {
            glm::vec2 invSize(1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlayTrisPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlayTrisLayout, 0, 1, &atlasSet, 0, nullptr);
            vkCmdPushConstants(cmd, overlayTrisLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(glm::vec2), &invSize);
            VkDeviceSize offset = lineBytes;
            vkCmdBindVertexBuffers(cmd, 0, 1, &f.lines, &offset);
            vkCmdDraw(cmd, uint32_t(trisDrawn), 1, 0, 0);
        }

        vkCmdEndRendering(cmd);
        if (f.feedback.active())
            f.feedback.end(vk, cmd);
        gpuPass.end();
        gpuFrame.end();
        for (uint32_t q : {kTimeMotionBlur})
        {
            timestamp(cmd, f, q);
            timestamp(cmd, f, q + 1);
        }
        timestamp(cmd, f, 3);
        v.timing.cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cpuStart).count();
        v.timing.meshDrawCalls = frameMeshDraws;
        v.timing.meshInstances = frameMeshInstances;
        v.timing.meshUploads = meshUploads;
        v.timing.streamedTextures = v.timing.streamedBytes = 0;
        v.timing.streamReads = streamLoader ? streamLoader->pending() : 0;
        for (const auto& [key, st] : streamed)
            if (st.texture && st.resident >= 0 && st.resident < st.texture->stream->mipLevels)
            {
                ++v.timing.streamedTextures;
                v.timing.streamedBytes += streaming::residentBytes(*st.texture, st.resident);
            }
        if (v.offscreen)
            return finishOffscreen(v, f, cmd);
        barrier(cmd, v.images[imageIndex], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, colorStage, colorWrite,
                VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0, VK_IMAGE_ASPECT_COLOR_BIT);
        vkEndCommandBuffer(cmd);

        VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        wait.semaphore = f.acquired;
        wait.stageMask = colorStage;
        VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        signal.semaphore = v.rendered[imageIndex];
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.waitSemaphoreInfoCount = 1;
        si.pWaitSemaphoreInfos = &wait;
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cbi;
        si.signalSemaphoreInfoCount = 1;
        si.pSignalSemaphoreInfos = &signal;
        checkQueue(vkQueueSubmit2(vk.queue, 1, &si, f.fence), "submit");

        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &v.rendered[imageIndex];
        pi.swapchainCount = 1;
        pi.pSwapchains = &v.swapchain;
        pi.pImageIndices = &imageIndex;
        {
            LILA_ZONE_N("Present");
            r = vkQueuePresentKHR(vk.queue, &pi);
        }
        checkQueue(r, "present");
        v.frameIndex = (v.frameIndex + 1) % kFramesInFlight;
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR)
        {
            v.needsRecreate = true;
            return true;
        }
        return false;
    }

    /** A 3D LUT as an RGBA16F image, filled by a copy recorded into cmd; the staging buffer goes with the frame. */
    Image uploadLut(VkCommandBuffer cmd, Frame& f, int size, const float* rgb)
    {
        Image img;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_3D;
        ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        ici.extent = {uint32_t(size), uint32_t(size), uint32_t(size)};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(vk.allocator, &ici, &aci, &img.image, &img.alloc, nullptr) != VK_SUCCESS)
            return {};
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = img.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_3D;
        vci.format = ici.format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(vk.device, &vci, nullptr, &img.view);

        const size_t count = size_t(size) * size * size;
        std::vector<uint16_t> half(count * 4);
        for (size_t i = 0; i < count; ++i)
        {
            for (int c = 0; c < 3; ++c)
                half[i * 4 + c] = glm::packHalf1x16(rgb[i * 3 + c]);
            half[i * 4 + 3] = glm::packHalf1x16(1.0f);
        }
        AllocatedBuffer staging = createBuffer(half.data(), half.size() * sizeof(uint16_t), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        f.staging.push_back(staging);
        barrier(cmd, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = ici.extent;
        vkCmdCopyBufferToImage(cmd, staging.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier(cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT);
        return img;
    }

    /** The view of a frame's LUT, uploaded the first time; the identity when it has none. */
    VkImageView lutView(VkCommandBuffer cmd, Frame& f, const std::shared_ptr<const Lut3D>& lut)
    {
        if (!identityLut.image)
        {
            float id[2 * 2 * 2 * 3];
            for (int b = 0, i = 0; b < 2; ++b)
                for (int g = 0; g < 2; ++g)
                    for (int r = 0; r < 2; ++r, ++i)
                    {
                        id[i * 3 + 0] = float(r);
                        id[i * 3 + 1] = float(g);
                        id[i * 3 + 2] = float(b);
                    }
            identityLut = uploadLut(cmd, f, 2, id);
        }
        if (!lut || lut->size < 2 || lut->rgb.size() < size_t(lut->size) * lut->size * lut->size * 3)
            return identityLut.view;
        auto it = luts.find(lut->key);
        if (it == luts.end())
            it = luts.emplace(lut->key, uploadLut(cmd, f, lut->size, lut->rgb.data())).first;
        return it->second.view ? it->second.view : identityLut.view;
    }

    /**
     * Copies the grading curves into the viewport's curves image when they changed (the compose sets read it at binding 5).
     * False when the image is missing.
     */
    bool updateCurves(VkCommandBuffer cmd, Frame& f, Viewport& v, const std::shared_ptr<const GradeCurves>& curves)
    {
        if (!v.curves.image || curves->values.size() < size_t(GradeCurves::kRows) * GradeCurves::kSize)
            return false;
        if (v.curvesKey == curves->key)
            return true;
        std::vector<uint16_t> half(curves->values.size());
        for (size_t i = 0; i < half.size(); ++i)
            half[i] = glm::packHalf1x16(curves->values[i]);
        AllocatedBuffer staging = createBuffer(half.data(), half.size() * sizeof(uint16_t), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        f.staging.push_back(staging);
        barrier(cmd, v.curves.image, v.curvesKey ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {uint32_t(GradeCurves::kSize), uint32_t(GradeCurves::kRows), 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, v.curves.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier(cmd, v.curves.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        v.curvesKey = curves->key;
        return true;
    }

    struct PostResult
    {
        bool bloom = false;
        bool autoExposure = false;
        bool lut = false;
        bool view = false;   // the OCIO view LUT is bound
        bool curves = false; // grading curves are bound
        bool flare = false;  // v.flareOut holds this frame's flare
        bool dirt = false;   // a lens dirt image is bound
    };

    /** Points the compose sets at the frame's lens dirt (or white) when it changed; true when dirt is bound. */
    bool updateDirt(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s)
    {
        const bool want = s.post.effects && s.post.flare.dirt && s.post.flare.dirtIntensity > 0.0f;
        VkImageView view = want ? postImageView(cmd, f, s.post.flare.dirt) : VK_NULL_HANDLE;
        const uint64_t key = view ? s.post.flare.dirt->key : 1;
        if (key != v.dirtKey)
        {
            Frame& other = v.frames[(v.frameIndex + 1) % kFramesInFlight];
            vkWaitForFences(vk.device, 1, &other.fence, VK_TRUE, UINT64_MAX);
            for (VkDescriptorSet set : v.composeSets)
                writeImage(set, 7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, view ? view : whiteAo.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           linearSampler);
            v.dirtKey = key;
        }
        return view != VK_NULL_HANDLE;
    }

    /**
     * The compute half of the post stack, between the TAA and the compose pass: auto exposure from a histogram of the
     * scene, the bloom chain, and the LUT the compose pass samples. input picks the scene (0) or a history (1, 2).
     */
    PostResult recordPostStack(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, int input)
    {
        PostResult r;
        if (!v.bloomDown.image || !v.composeSets[input])
            return r;
        constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
        constexpr auto write = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
        if (!v.postImagesReady)
        {
            barrier(cmd, v.bloomDown.image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute, 0, compute, read | write, color, v.bloomLevels);
            barrier(cmd, v.bloomUp.image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute, 0, compute, read | write, color, v.bloomLevels);
            barrier(cmd, v.exposureState.image, VK_IMAGE_LAYOUT_UNDEFINED, general, compute, 0, compute | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                    read | write | VK_ACCESS_2_TRANSFER_WRITE_BIT, color);
            v.postImagesReady = true;
        }

        // The LUT binding is part of the compose sets, so changing it waits for the frame still reading them.
        const VkImageView lut = lutView(cmd, f, s.post.effects ? s.post.lut : nullptr);
        if (uint64_t(lut) != v.lutKey)
        {
            Frame& other = v.frames[(v.frameIndex + 1) % kFramesInFlight];
            vkWaitForFences(vk.device, 1, &other.fence, VK_TRUE, UINT64_MAX);
            for (VkDescriptorSet set : v.composeSets)
                writeImage(set, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lut, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, linearSampler);
            v.lutKey = uint64_t(lut);
        }
        r.lut = lut != identityLut.view && s.post.lutIntensity > 0.0f;
        const VkImageView viewLut = lutView(cmd, f, s.post.view ? s.post.view->lut : nullptr);
        if (uint64_t(viewLut) != v.viewLutKey)
        {
            Frame& other = v.frames[(v.frameIndex + 1) % kFramesInFlight];
            vkWaitForFences(vk.device, 1, &other.fence, VK_TRUE, UINT64_MAX);
            for (VkDescriptorSet set : v.composeSets)
                writeImage(set, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, viewLut, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, linearSampler);
            v.viewLutKey = uint64_t(viewLut);
        }
        r.view = s.post.view && viewLut != identityLut.view;
        r.curves = s.post.effects && s.post.curves && updateCurves(cmd, f, v, s.post.curves);

        if (s.post.autoExposure && histogramPipeline && averagePipeline)
        {
            const VkClearColorValue zero{};
            const VkImageSubresourceRange range{color, 0, 1, 0, 1};
            barrier(cmd, v.histogram.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, compute, 0,
                    VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, color);
            vkCmdClearColorImage(cmd, v.histogram.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
            barrier(cmd, v.histogram.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, general, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, compute, read | write, color);
            const auto now = std::chrono::steady_clock::now();
            float blend = 1.0f;
            if (!v.exposureValid)
            {
                vkCmdClearColorImage(cmd, v.exposureState.image, general, &zero, 1, &range);
                barrier(cmd, v.exposureState.image, general, general, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, compute,
                        read | write, color);
            }
            else if (s.post.exposureSpeed > 0.0f && !v.offscreen)
            {
                const float dt = std::min(std::chrono::duration<float>(now - v.lastExposure).count(), 0.25f);
                blend = 1.0f - std::exp(-dt * s.post.exposureSpeed);
            }
            v.lastExposure = now;
            v.exposureValid = true;
            ExposurePush ep;
            ep.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
            ep.range = glm::vec4(-10.0f, 8.0f, s.post.exposureMin, s.post.exposureMax);
            ep.adapt = glm::vec4(blend, s.post.exposureCompensation, 0.5f, 0.95f);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, histogramPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, exposureLayout, 0, 1, &v.exposureSets[input], 0, nullptr);
            vkCmdPushConstants(cmd, exposureLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ep), &ep);
            vkCmdDispatch(cmd, (v.extent.width / 4 + 15) / 16 + 1, (v.extent.height / 4 + 15) / 16 + 1, 1);
            barrier(cmd, v.histogram.image, general, general, compute, write, compute, read, color);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, averagePipeline);
            vkCmdDispatch(cmd, 1, 1, 1);
            barrier(cmd, v.exposureState.image, general, general, compute, write, fragment | compute, read, color);
            r.autoExposure = true;
        }
        else
            v.exposureValid = false;

        // Halation glows through the bloom chain too, so either one runs it.
        if (s.post.effects && (s.post.bloom > 0.0f || s.post.halation > 0.0f) && v.bloomLevels > 1 && bloomDownPipeline && bloomUpPipeline)
        {
            auto levelSize = [&](uint32_t m) {
                return glm::uvec2(std::max(v.extent.width / 2 >> m, 1u), std::max(v.extent.height / 2 >> m, 1u));
            };
            auto dispatch = [&](VkPipeline pipeline, VkDescriptorSet set, glm::uvec2 size, glm::vec2 srcTexel, float first, float radius) {
                BloomPush bp;
                bp.size = glm::vec4(float(size.x), float(size.y), srcTexel.x, srcTexel.y);
                bp.params = glm::vec4(first, radius, 0.0f, 0.0f);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomLayout, 0, 1, &set, 0, nullptr);
                vkCmdPushConstants(cmd, bloomLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(bp), &bp);
                vkCmdDispatch(cmd, (size.x + 7) / 8, (size.y + 7) / 8, 1);
            };
            barrier(cmd, v.bloomDown.image, general, general, fragment | compute, read, compute, write, color, v.bloomLevels);
            barrier(cmd, v.bloomUp.image, general, general, fragment | compute, read, compute, write, color, v.bloomLevels);
            for (uint32_t mip = 0; mip < v.bloomLevels; ++mip)
            {
                const glm::uvec2 src = mip == 0 ? glm::uvec2(v.extent.width, v.extent.height) : levelSize(mip - 1);
                dispatch(bloomDownPipeline, mip == 0 ? v.bloomSets[input] : v.bloomSets[kComposeInputs + mip - 1], levelSize(mip), 1.0f / glm::vec2(src),
                         mip == 0 ? 1.0f : 0.0f, 1.0f);
                barrier(cmd, v.bloomDown.image, general, general, compute, write, compute, read, color, v.bloomLevels);
            }
            for (int mip = int(v.bloomLevels) - 2; mip >= 0; --mip)
            {
                dispatch(bloomUpPipeline, v.bloomSets[kComposeInputs + kMaxBloomLevels - 1 + mip], levelSize(mip), 1.0f / glm::vec2(levelSize(mip + 1)), 0.0f,
                         std::max(s.post.bloomRadius, 0.1f));
                barrier(cmd, v.bloomUp.image, general, general, compute, write, compute | fragment, read, color, v.bloomLevels);
            }
            r.bloom = true;
        }
        return r;
    }

    /** Push constants for the compose pass from the frame's post settings and what recordPostStack produced. */
    ComposeParams composeParams(const Viewport& v, const FrameState& s, const PostResult& r) const
    {
        const PostSettings& p = s.post;
        ComposeParams c{};
        c.params = glm::vec4(s.gamma, p.dither ? 1.0f : 0.0f, 1.0f, float(int(p.tonemapper)));
        c.grade = glm::vec4(p.contrast, p.saturation, p.effects ? 1.0f : 0.0f, float(p.agxLook));
        c.white = glm::vec4(p.whiteBalance, r.lut ? std::clamp(p.lutIntensity, 0.0f, 1.0f) : 0.0f);
        c.lift = glm::vec4(p.lift, std::max(p.vignette, 0.0f));
        c.gamma = glm::vec4(p.gamma, std::max(p.grain, 0.0f));
        c.gain = glm::vec4(p.gain, float(frameCounter % 4096));
        c.lens = glm::vec4(std::max(p.chromaticAberration, 0.0f), p.distortion, std::max(p.sharpen, 0.0f), r.bloom ? std::clamp(p.bloom, 0.0f, 1.0f) : 0.0f);
        if (r.bloom && p.bloom <= 0.0f && p.halation > 0.0f)
            c.lens.w = 0.0f;
        c.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
        c.misc = glm::vec4(r.autoExposure ? 1.0f : 0.0f, 1.0f / float(std::max(v.bloomLevels, 1u)), p.view ? p.view->shaperMin : 0.0f,
                           p.view ? p.view->shaperMax : 1.0f);
        if (r.view)
            c.params.w = 4.0f;
        c.offset = glm::vec4(p.offset, p.offsetMaster);
        c.masters = glm::vec4(p.liftMaster, p.gammaMaster, p.gainMaster, r.curves ? 1.0f : 0.0f);
        c.shadows = glm::vec4(p.shadows, p.shadowsRange);
        c.midtones = glm::vec4(p.midtones, 0.0f);
        c.highlights = glm::vec4(p.highlights, p.highlightsRange);
        c.flare = glm::vec4(r.flare ? 1.0f : 0.0f, r.dirt ? p.flare.dirtIntensity : 0.0f, r.dirt ? 1.0f : 0.0f, 0.0f);
        c.halation = glm::vec4(r.bloom ? std::max(p.halation, 0.0f) : 0.0f, std::max(p.halationThreshold, 0.0f), 0.0f, 0.0f);
        c.halationTint = glm::vec4(p.halationTint, 0.0f);
        c.grain = glm::vec4(p.grainSize, std::clamp(p.grainColor, 0.0f, 1.0f), std::clamp(p.grainResponse, 0.0f, 1.0f), 0.0f);
        c.letterbox = glm::vec4(std::max(p.letterboxAspect, 0.0f), std::clamp(p.letterboxOpacity, 0.0f, 1.0f), 0.0f, 0.0f);
        return c;
    }

    /** Filters postColor (the composed scene) over every pixel of the frame pass; lines and overlays then draw on top unfiltered. */
    void recordPost(VkCommandBuffer cmd, Viewport& v, const FrameState& s)
    {
        LILA_ZONE();

        PostPush p;
        p.size = glm::vec4(float(v.extent.width), float(v.extent.height), 1.0f / float(v.extent.width), 1.0f / float(v.extent.height));
        p.params = glm::vec4(s.kuwahara ? 1.0f : 0.0f, std::clamp(s.kuwaharaRadius, 1.0f, 12.0f), 0.0f, 0.0f);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postLayout, 0, 1, &v.postSet, 0, nullptr);
        vkCmdPushConstants(cmd, postLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    /** Copies the offscreen target into the readback buffer and waits for the GPU. Never asks for a retry. */
    bool finishOffscreen(Viewport& v, Frame& f, VkCommandBuffer cmd)
    {
        if (!v.readbackWanted)
        {
            // An intermediate frame of an accumulation: the next one waits for it through the frame's fence.
            vkEndCommandBuffer(cmd);
            VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
            cbi.commandBuffer = cmd;
            VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            si.commandBufferInfoCount = 1;
            si.pCommandBufferInfos = &cbi;
            checkQueue(vkQueueSubmit2(vk.queue, 1, &si, f.fence), "submit");
            v.frameIndex = (v.frameIndex + 1) % kFramesInFlight;
            return false;
        }
        if (v.hdrWanted && v.pathTraced && v.pathTrace)
            pathTracer.recordReadback(vk, cmd, *v.pathTrace);
        else if (v.hdrWanted && v.hdrReadback.buffer)
        {
            // The light before tonemapping: the temporal history when it ran, else the resolved scene.
            const bool history = v.historyValid;
            const VkImage src = history ? v.history[v.historyIndex].image : v.scene.image;
            const VkImageLayout layout = history ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier(cmd, src, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            VkBufferImageCopy hr{};
            hr.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            hr.imageExtent = {v.extent.width, v.extent.height, 1};
            vkCmdCopyImageToBuffer(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v.hdrReadback.buffer, 1, &hr);
            barrier(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            if (v.depthReadback.buffer && v.frameDepthImage)
            {
                constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                barrier(cmd, v.frameDepthImage, v.frameDepthLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        depthStage | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
                VkBufferImageCopy dr{};
                dr.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                dr.imageExtent = {v.extent.width, v.extent.height, 1};
                vkCmdCopyImageToBuffer(cmd, v.frameDepthImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v.depthReadback.buffer, 1, &dr);
                barrier(cmd, v.frameDepthImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v.frameDepthLayout, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                        depthStage | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0, VK_IMAGE_ASPECT_DEPTH_BIT);
            }
        }
        barrier(cmd, v.images[0], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {v.extent.width, v.extent.height, 1};
        vkCmdCopyImageToBuffer(cmd, v.images[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v.readback.buffer, 1, &region);
        vkEndCommandBuffer(cmd);

        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cbi;
        checkQueue(vkQueueSubmit2(vk.queue, 1, &si, f.fence), "submit");
        vkWaitForFences(vk.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
        f.feedback.collect();
        readTimings(v, f);
        vmaInvalidateAllocation(vk.allocator, v.readback.alloc, 0, VK_WHOLE_SIZE);
        if (v.hdrReadback.alloc)
            vmaInvalidateAllocation(vk.allocator, v.hdrReadback.alloc, 0, VK_WHOLE_SIZE);
        if (v.depthReadback.alloc)
            vmaInvalidateAllocation(vk.allocator, v.depthReadback.alloc, 0, VK_WHOLE_SIZE);
        v.frameIndex = (v.frameIndex + 1) % kFramesInFlight;
        return false;
    }

    /** Render thread: one capture on a throwaway offscreen viewport. */
    void runOffscreen(OffscreenJob& job)
    {
        LILA_ZONE();

        Viewport v;
        v.offscreen = true;
        v.width = job.width;
        v.height = job.height;
        initFrames(v);
        v.needsRecreate = true;
        // Repeats reuse the targets, so their timings are steady-state frames like a live viewport's. Every frame draws the same
        // state, so with temporal antialiasing on they average into one supersampled image.
        v.renderingSerial = 1;
        v.hdrWanted = job.hdr;
        std::vector<Renderer::FrameStats> runs;
        if (job.frames.empty())
            job.frames.push_back(std::move(job.state));
        const int each = job.frames.size() > 1 ? std::max(job.samples, 1) : std::max({job.repeat, job.samples, 1});
        const size_t total = job.frames.size() * size_t(each);
        size_t drawn = 0;
        for (FrameState& frame : job.frames)
            for (int i = 0; i < each; ++i)
            {
                // Timing runs read every frame back, so each one's timestamps are collected.
                v.readbackWanted = ++drawn == total || job.repeat > 1;
                auto s = std::make_shared<FrameState>(frame);
                render(v, s);
                runs.push_back(v.timing);
            }
        if (job.hdr && v.pathTraced && v.pathTrace)
            job.hdrPixels = pathTracer.readback(vk, *v.pathTrace);
        else if (v.hdrMapped)
        {
            const size_t count = size_t(v.extent.width) * v.extent.height;
            job.hdrPixels.resize(count * 4);
            const auto* half = static_cast<const uint16_t*>(v.hdrMapped);
            tbb::parallel_for(size_t(0), count, [&](size_t i) {
                glm::vec4 c(glm::unpackHalf1x16(half[i * 4]), glm::unpackHalf1x16(half[i * 4 + 1]), glm::unpackHalf1x16(half[i * 4 + 2]),
                            glm::unpackHalf1x16(half[i * 4 + 3]));
                // Undo the scene target's compression (scene_color.slang), and the coverage premultiplying it.
                const float m = std::max({c.r, c.g, c.b});
                glm::vec3 rgb = glm::vec3(c) / std::max(1.0f - m, 1.0f / 65504.0f);
                if (c.a > 1e-4f && c.a < 1.0f)
                    rgb /= c.a;
                job.hdrPixels[i * 4] = rgb.r;
                job.hdrPixels[i * 4 + 1] = rgb.g;
                job.hdrPixels[i * 4 + 2] = rgb.b;
                job.hdrPixels[i * 4 + 3] = std::clamp(c.a, 0.0f, 1.0f);
            });
        }
        if (v.depthMapped)
        {
            const auto* d = static_cast<const float*>(v.depthMapped);
            job.depthPixels.assign(d, d + size_t(v.extent.width) * v.extent.height);
        }
        std::nth_element(runs.begin(), runs.begin() + runs.size() / 2, runs.end(),
                         [](const Renderer::FrameStats& a, const Renderer::FrameStats& b) { return a.gpuMs < b.gpuMs; });
        job.timing = runs[runs.size() / 2];
        job.timing.frames = runs.size();
        if (v.readbackMapped)
        {
            const auto* src = static_cast<const uint8_t*>(v.readbackMapped);
            job.pixels.assign(src, src + size_t(v.extent.width) * v.extent.height * 4);
            // The pipelines target whatever the swapchain picked; callers always get BGRA.
            if (v.format == VK_FORMAT_R8G8B8A8_SRGB || v.format == VK_FORMAT_R8G8B8A8_UNORM)
                for (size_t i = 0; i + 3 < job.pixels.size(); i += 4)
                    std::swap(job.pixels[i], job.pixels[i + 2]);
            job.ok = true;
        }
        else
            job.error = "offscreen target could not be created";
        destroyViewport(v);
    }

    /** mesh.slang's params.w: 0 studio rig, 1 environment, 2 flat, 3 sculpt rig. */
    float lightingParam(const FrameState& s) const
    {
        switch (s.lighting)
        {
        case FrameState::Lighting::Flat: return 2.0f;
        case FrameState::Lighting::Sculpt: return 3.0f;
        case FrameState::Lighting::Environment: return envLoaded ? 1.0f : 0.0f;
        default: return 0.0f;
        }
    }

    glm::vec4 envParams(const FrameState& s) const
    {
        float r = glm::radians(s.envRotation);
        return {std::cos(r), std::sin(r), s.envIntensity, envMaxLod};
    }

    /**
     * Makes s an external renderer's frame: no shaded meshes, AO, post, contact shadows or backdrop, and the wires and
     * highlights that remain hide behind the external depth.
     */
    static void handOverScene(FrameState& s)
    {
        std::vector<MeshDraw>& meshes = s.meshes.edit();
        for (MeshDraw& d : meshes)
        {
            d.flags &= ~uint32_t(DrawShaded);
            if (drawsWire(d))
                d.flags |= DrawWireDepth;
        }
        std::erase_if(meshes, [](const MeshDraw& d) { return !drawsWire(d); });
        s.envBackground = false;
        s.ambientOcclusion = false;
        s.kuwahara = false;
        s.ink.on = false;
        s.groundShadow = 0.0f;
    }

    /**
     * An external renderer's image in the frame pass, under the composed scene (its wires and highlights): reference
     * images behind it, then the image, then the grid against its depth. Display space, so its colours come through exactly.
     */
    void drawUnderScene(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj)
    {
        drawImagePlanes(cmd, s, viewProj, ImagePlaneDraw::Depth::Behind, false);
        drawExternal(cmd, s, externalPipeline);
        if (s.externalDepth)
            drawFrameGrid(cmd, s, viewProj, 0.0f);
    }

    /** The grid in display space in the frame pass, sunk by sinkPixels of its depth slope (GridPush::origin.w). */
    void drawFrameGrid(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj, float sinkPixels)
    {
        if (!gridFramePipeline || !s.grid)
            return;
        GridPush gp{};
        gp.volumes = frameVolumeOut;
        gp.volumeWidth = frameVolumeWidth;
        gp.volumeHeight = frameVolumeHeight;
        gp.viewProj = viewProj;
        gp.invViewProj = glm::inverse(viewProj);
        gp.eye = glm::vec4(glm::vec3(s.eye), 1.0f);
        gp.params = glm::vec4(s.gridSpacing, float(s.gridMajorEvery), s.zUp ? 1.0f : 0.0f, -1.0f);
        gp.color = glm::vec4(s.gridColor, 1.0f);
        gp.axisX = glm::vec4(s.gridAxisX, 1.0f);
        gp.axisZ = glm::vec4(s.gridAxisZ, 1.0f);
        gp.origin = glm::vec4(glm::vec3(s.gridOrigin), sinkPixels);
        gp.offset = gridOffset(s);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gridFramePipeline);
        vkCmdPushConstants(cmd, gridLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(GridPush), &gp);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    /** Reference images over the composed scene; behind ones only where the scene drew nothing. */
    void drawOverScene(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj)
    {
        if (!s.externalScene)
        {
            drawWireCover(cmd, viewProj);
            drawImagePlanes(cmd, s, viewProj, ImagePlaneDraw::Depth::Behind, false);
        }
        // Opaque planes in the scene write depth; see-through ones blend over them afterwards.
        drawImagePlanes(cmd, s, viewProj, ImagePlaneDraw::Depth::Scene, false);
        drawImagePlanes(cmd, s, viewProj, ImagePlaneDraw::Depth::Scene, true);
        drawImagePlanes(cmd, s, viewProj, ImagePlaneDraw::Depth::Front, false);
    }

    /** The external renderer's image over the cleared background, writing its depth where it has some. */
    void drawExternal(VkCommandBuffer cmd, const FrameState& s, VkPipeline pipeline)
    {
        if (!pipeline || !s.externalColor || textureKey(s.externalColor, 0) == 0)
            return;
        LILA_ZONE();

        Material mat;
        mat.baseColorMap = s.externalColor;
        const bool depth = s.externalDepth && textureKey(s.externalDepth, 0) != 0;
        if (depth)
            mat.normalMap = s.externalDepth;
        VkDescriptorSet set = materialSet(&mat);
        if (!set)
            return;
        ExternalPush p;
        const float w = float(std::max(s.externalColor->width, 1)), h = float(std::max(s.externalColor->height, 1));
        p.size = glm::vec4(w, h, 1.0f / w, 1.0f / h);
        p.projZ = glm::vec4(float(s.proj[2][2]), float(s.proj[3][2]), float(s.proj[2][3]), float(s.proj[3][3]));
        p.params = glm::vec4(!depth ? 0.0f : s.externalDepthUnproject ? 2.0f : 1.0f, s.externalBottomUp ? 1.0f : 0.0f,
                             s.externalPremultiplied ? 1.0f : 0.0f, s.externalExposure);
        p.unproject = s.externalDepthUnproject.value_or(glm::vec4(0.0f));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, externalLayout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, externalLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    /** One depth group of image planes, in frame order. In the scene group, blended picks the see-through ones. */
    void drawImagePlanes(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj, ImagePlaneDraw::Depth depth, bool blended)
    {
        if (s.imagePlanes.empty())
            return;
        LILA_ZONE();

        bool scene = depth == ImagePlaneDraw::Depth::Scene;
        const bool behind = depth == ImagePlaneDraw::Depth::Behind;
        VkPipeline pipeline = behind ? imageBehindPipeline : !scene ? imageOverPipeline : blended ? imageBlendPipeline : imageDepthPipeline;
        if (!pipeline)
            return;
        bool bound = false;
        for (const ImagePlaneDraw& p : s.imagePlanes)
        {
            if (p.depth != depth || !p.image || (scene && (p.opacity < 0.999f) != blended) || textureKey(p.image, 0) == 0)
                continue;
            Material material;
            material.baseColorMap = p.image;
            VkDescriptorSet set = materialSet(&material);
            if (!set)
                continue;
            if (!bound)
            {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                bound = true;
            }
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, imagePlaneLayout, 0, 1, &set, 0, nullptr);
            ImagePlanePush push;
            push.viewProj = viewProj;
            for (int i = 0; i < 4; ++i)
                push.corners[i] = glm::vec4(glm::vec3(p.corners[i]), p.screen ? 0.0f : 1.0f);
            const glm::vec2 rect[4] = {{p.uv.x, p.uv.y}, {p.uv.z, p.uv.y}, {p.uv.z, p.uv.w}, {p.uv.x, p.uv.w}};
            const glm::vec2* uv = p.cornerUvs ? p.cornerUv : rect;
            push.uv[0] = glm::vec4(uv[0], uv[1]);
            push.uv[1] = glm::vec4(uv[2], uv[3]);
            push.params = glm::vec4(std::clamp(p.opacity, 0.0f, 1.0f), p.brightness, p.contrast, p.grayscale ? 1.0f : 0.0f);
            push.texel = glm::vec4(0.5f / float(std::max(p.image->width, 1)), 0.5f / float(std::max(p.image->height, 1)), 0.0f, behind ? 1.0f : 0.0f);
            push.outline = glm::vec4(p.outlineColor, p.outline ? 1.0f : 0.0f);
            push.key = p.key;
            push.tint = p.tint;
            vkCmdPushConstants(cmd, imagePlaneLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
            vkCmdDraw(cmd, 6, 1, 0, 0);
        }
    }

    /** A soft blob under each shaded mesh that rests near the ground, fading out as it lifts off. */
    void drawContactShadows(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj, Viewport* v = nullptr)
    {
        LILA_ZONE();

        int up = s.zUp ? 2 : 1;
        int a0 = 0, a1 = s.zUp ? 1 : 2;
        if (!contactPipeline || s.groundShadow <= 0.0f || (s.renderOrigin + s.eye)[up] <= 0.0)
            return;
        // The blobs depend only on the draws: worked out once while the frame draws the same list.
        std::vector<ContactPush> scratch;
        std::vector<glm::dvec3> scratchCenters;
        std::vector<ContactPush>& blobs = v ? v->keptContacts : scratch;
        std::vector<glm::dvec3>& centers = v ? v->keptContactCenters : scratchCenters;
        const glm::vec2 key(s.groundShadow, s.zUp ? 1.0f : 0.0f);
        if (!v || !v->keptContactsValid || v->keptContactKey != key)
        {
            blobs.clear();
            centers.clear();
            for (const MeshDraw& d : s.meshes)
            {
                if (!(d.flags & DrawShaded) || (d.flags & DrawNoCast) || !d.mesh || d.mesh->indices.empty())
                    continue;
                // One blob per instance: a blob over all of them would darken the whole area an array or crowd covers.
                const size_t count = d.instances && !d.instances->empty() ? d.instances->size() : 1;
                for (size_t k = 0; k < count && blobs.size() < 8192; ++k)
                {
                    const glm::dmat4 world = d.instances && !d.instances->empty() ? d.world * glm::dmat4((*d.instances)[k]) : d.world;
                    glm::dvec3 lo(DBL_MAX), hi(-DBL_MAX);
                    for (int c = 0; c < 8; ++c)
                    {
                        glm::dvec3 corner((c & 1) ? d.mesh->boundsMax.x : d.mesh->boundsMin.x, (c & 2) ? d.mesh->boundsMax.y : d.mesh->boundsMin.y,
                                          (c & 4) ? d.mesh->boundsMax.z : d.mesh->boundsMin.z);
                        glm::dvec3 w(world * glm::dvec4(corner, 1.0));
                        lo = glm::min(lo, w);
                        hi = glm::max(hi, w);
                    }
                    glm::vec3 half((hi - lo) * 0.5);
                    float size = std::max(half[a0], half[a1]);
                    float gap = float(lo[up]);
                    if (size <= 0.0f || hi[up] <= 0.0)
                        continue;
                    float opacity = s.groundShadow * (1.0f - std::clamp(gap / size, 0.0f, 1.0f));
                    if (opacity <= 0.0f)
                        continue;

                    ContactPush& p = blobs.emplace_back();
                    glm::dvec3 center = (lo + hi) * 0.5;
                    center[up] = 0.0;
                    centers.push_back(center);
                    p.center = glm::vec4(0.0f, 0.0f, 0.0f, opacity);
                    // The blob reaches past the footprint by a fraction of the object's size so it reads as soft occlusion.
                    glm::vec3 axisA(0.0f), axisB(0.0f);
                    float spread = size * 0.6f;
                    axisA[a0] = half[a0] + spread;
                    axisB[a1] = half[a1] + spread;
                    p.axisA = glm::vec4(axisA, size / (size + spread));
                    p.axisB = glm::vec4(axisB, 0.0f);
                }
            }
            if (v)
            {
                v->keptContactsValid = true;
                v->keptContactKey = key;
            }
        }
        if (blobs.empty())
            return;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, contactPipeline);
        for (size_t i = 0; i < blobs.size(); ++i)
        {
            ContactPush& p = blobs[i];
            p.viewProj = viewProj;
            p.center = glm::vec4(relativeTo(centers[i], s.renderOrigin), p.center.w);
            vkCmdPushConstants(cmd, contactLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
            vkCmdDraw(cmd, 6, 1, 0, 0);
        }
    }

    /**
     * kNoHandle when a map is missing or none of it uploaded, else something other than kNoHandle: its table handle on
     * the bindless path.
     */
    uint32_t mapHandle(const TexturePtr& t, uint64_t placeholder)
    {
        if (!t || textureKey(t, 0) == 0)
            return kNoHandle;
        if (!bindless)
            return 0;
        if (!frameTableAddress)
            return kNoHandle;
        auto it = frameHandles.find({t->key, placeholder});
        return it != frameHandles.end() ? it->second : kNoHandle;
    }

    /** A draw's material sections, or one section of slot 0 covering the whole mesh. */
    static std::span<const MeshSection> sectionsOf(const MeshDraw& d, const GpuMesh& g, MeshSection& whole)
    {
        if (!d.mesh->sections.empty())
            return d.mesh->sections;
        whole = {0, 0, g.indexCount};
        return {&whole, 1};
    }

    /**
     * Points frameRecords at the view's section records, rebuilt unless the frame draws the same list under the same
     * settings as the last; only the per-frame addresses and the eye are refreshed then.
     */
    void prepareRecords(Viewport& v, const FrameState& s, bool sameMeshes)
    {
        LILA_ZONE();
        RecordKey key;
        key.params = glm::vec4(s.exposure, s.zUp ? 1.0f : 0.0f, s.rigRotation, lightingParam(s));
        key.env = envParams(s);
        key.backTint = s.backfaceTint;
        key.gamma = s.gamma;
        key.keyTilt = s.rigTilt;
        key.saturation = s.envLightSaturation;
        key.lightCount = frameLightCount;
        key.bevel = frameBevel;
        key.grey = s.greyBaseColor;
        key.twoSided = s.twoSidedLighting;
        key.xray = s.xray;
        key.table = frameTableAddress != 0;
        key.instances = frameInstanceAddress != 0;
        key.bindless = bindless;
        key.wire = shaderWireFor(s);
        key.uploads = uploadEpoch;
        key.evictions = meshEvictions;
        key.textureTable.assign(frameTable.begin() + std::min<size_t>(frameTable.size(), vt::kTableHeaderWords), frameTable.end());
        std::vector<SectionRecord>& records = v.offscreen ? offscreenRecords : v.keptRecords;
        frameRecords = &records;
        if (!v.offscreen && sameMeshes && v.keptRecordsValid && key == v.keptRecordKey)
        {
            for (SectionRecord& r : records)
            {
                r.push.instances = frameInstanceAddress;
                r.push.lights = frameLightAddress;
                r.push.eye = glm::vec4(glm::vec3(s.eye), r.push.eye.w);
                if (r.material)
                    r.push.textureTable = frameTableAddress;
            }
            // Nothing else looks these meshes up this frame, and evictMeshes frees what goes unused.
            for (GpuMesh* g : v.keptGpuMeshes)
                g->lastUsed = frameCounter;
            return;
        }
        records.clear();
        v.keptGpuMeshes.clear();
        if (frameInstanceAddress)
            for (uint32_t bi = 0; bi < frameBatches.shaded.size(); ++bi)
            {
                const DrawBatch& b = frameBatches.shaded[bi];
                if (b.count == 0)
                    continue;
                const MeshDraw& d = *b.draw;
                GpuMesh* g = d.mesh ? gpuMesh(d.mesh) : nullptr;
                if (!g)
                    continue;
                v.keptGpuMeshes.push_back(g);
                if (d.mesh->shareVertices)
                    if (auto base = meshCache.find(d.mesh->shareVertices->key); base != meshCache.end())
                        v.keptGpuMeshes.push_back(&base->second);
                for (MeshSection whole; const MeshSection& sec : sectionsOf(d, *g, whole))
                {
                    SectionRecord r;
                    r.batch = bi;
                    r.section = sec;
                    r.mesh = g;
                    r.push = sectionPush(s, b, *g, sec, r.set);
                    const Material* mat = sec.material < d.materials.size() ? &d.materials[sec.material] : nullptr;
                    r.material = mat != nullptr;
                    r.translucent = mat && (mat->flags & MatTranslucent);
                    r.lean = leanPush(r.push.flags, r.push.style);
                    r.plain = plainPush(r.push);
                    if (r.set)
                        records.push_back(r);
                }
            }
        v.keptRecordKey = std::move(key);
        v.keptRecordsValid = !v.offscreen;
    }

    /**
     * The push constants of one material section of a batch, everything but viewProj, and the descriptor set it samples
     * through (null when there is none, and nothing draws).
     */
    MeshPush sectionPush(const FrameState& s, const DrawBatch& b, const GpuMesh& g, const MeshSection& sec, VkDescriptorSet& set)
    {
        const MeshDraw& d = *b.draw;
        const Material* mat = sec.material < d.materials.size() ? &d.materials[sec.material] : nullptr;
        MeshPush p;
        p.instances = frameInstanceAddress;
        p.firstInstance = b.first;
        p.eye = glm::vec4(glm::vec3(s.eye), std::max(d.drawOffset, 0.0f));
        p.params = glm::vec4(s.exposure, s.zUp ? 1.0f : 0.0f, 0.0f, lightingParam(s));
        p.keyTilt = glm::radians(s.rigTilt);
        p.env = envParams(s);
        p.gamma = s.gamma;
        p.lights = frameLightAddress;
        p.lightCount = frameLightCount;
        // Channels take the low 20 bits, the material's ink slot the next 11; the top one says no shadows fall here.
        p.lightPad = (d.lightingChannels & 0xFFFFFu) | (inkSlot(mat) << 20) | ((d.flags & DrawNoReceive) ? 0x80000000u : 0u);
        if (mat)
        {
            p.extra = glm::vec4(mat->bevelRadius, frameBevel ? 1.0f : 0.0f, 0.0f, glm::radians(s.rigRotation));
            p.base = glm::vec4(mat->baseColor, mat->roughness);
            p.surface = glm::vec4(mat->metallic, mat->specular, mat->opacity, mat->opacityClip);
            p.emissive = mat->emissive;
            p.flags = mat->flags;
            if (isTwoChannelNormal(mat->normalMap))
                p.flags |= kNormalXY;
            p.sampling = mat->sampling;
            // Maps whose upload failed fall back to the constants.
            const uint32_t base = mapHandle(mat->baseColorMap, kWhiteSrgbKey), normal = mapHandle(mat->normalMap, kFlatNormalKey);
            const uint32_t orm = mapHandle(mat->ormMap, kWhiteLinearKey), emissive = mapHandle(mat->emissiveMap, kWhiteSrgbKey);
            if (base == kNoHandle)
                p.flags &= ~MatBaseColorMap;
            if (normal == kNoHandle)
                p.flags &= ~(MatNormalMap | MatNormalGreenUp);
            if (orm == kNoHandle)
                p.flags &= ~(MatMetallicMap | MatRoughnessMap | MatOcclusionMap);
            if (emissive == kNoHandle)
                p.flags &= ~MatEmissiveMap;
            if (s.greyBaseColor && !mat->keepBaseColor)
            {
                p.base = glm::vec4(glm::vec3(0.5f), mat->roughness);
                p.flags |= kGreyBase;
            }
            p.maps[0] = base | normal << 16;
            p.maps[1] = orm | emissive << 16;
            if (!bindless)
            {
                // The maps bound are a UDIM set's atlas where there is one: its grid per map, 8 bits each.
                auto grid = [&](const TexturePtr& t) -> uint32_t {
                    return t && t->isUdimSet() && t->atlas && textureKey(t, 0) != 0 ? uint32_t(t->atlasCols) | uint32_t(t->atlasRows) << 4 : 0u;
                };
                p.maps[0] = grid(mat->baseColorMap) | grid(mat->normalMap) << 8 | grid(mat->ormMap) << 16 | grid(mat->emissiveMap) << 24;
                p.maps[1] = 0;
            }
            p.textureTable = frameTableAddress;
            if (frameTableAddress)
                if (auto it = frameStyles.find({&d, sec.material}); it != frameStyles.end())
                {
                    p.style = it->second;
                    if (frameGrunge.contains({&d, sec.material}))
                        p.flags |= kGrunge;
                }
        }
        else
        {
            p.base = glm::vec4(d.baseColor, d.roughness);
            p.surface = glm::vec4(0.0f, 0.5f, 1.0f, 0.3333f);
            p.flags = MatTwoSided;
        }
        p.extra.z = std::clamp(s.envLightSaturation, 0.0f, 1.0f);
        if (b.tinted && !(p.flags & (MatNoInstanceColor | kGreyBase)))
            p.flags |= kInstanceColor;
        p.flags &= ~uint32_t(MatNoInstanceColor);
        if (d.vertexColors != VertexColorMode::Off)
            p.flags |= (d.vertexColors == VertexColorMode::Unlit ? kVertexColorUnlit : kVertexColorShaded) |
                       (uint32_t(d.colorChannel) << kColorChannelShift);
        if (!s.twoSidedLighting)
            p.flags |= kOneSidedLighting;
        if (s.backfaceTint.a > 0.0f)
            p.backTint = glm::packUnorm4x8(glm::clamp(s.backfaceTint, 0.0f, 1.0f));
        if (s.xray)
        {
            p.flags |= MatTranslucent;
            p.surface.z *= kXrayOpacity;
            p.surface.w *= kXrayOpacity; // masked cutouts stay where they were
        }
        set = bindless ? bindlessSet : materialSet(mat);
        if (b.wire)
        {
            const uint32_t first = std::min(sec.firstIndex, g.indexCount);
            p.edgeMask = g.edgeMask.address;
            p.firstTriangle = first / 3;
            p.wireWidth = std::max(d.wireWidth, 1.0f);
        }
        return p;
    }

    /** Records one section draw of count placements from first with whichever mesh pipeline is bound. */
    void emitSection(VkCommandBuffer cmd, const FrameState& s, MeshPush& p, VkDescriptorSet set, const GpuMesh& g, const MeshSection& sec,
                     uint32_t count, const glm::mat4& viewProj, VkDescriptorSet& boundSet)
    {
        p.viewProj = viewProj;
        if (set != boundSet)
        {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 1, 1, &set, 0, nullptr);
            boundSet = set;
        }
        // The viewport toggle decides, as Maya's does: one-sided materials show their back faces with it off. An outline
        // hull's material culls regardless, or its inside-out faces would cover the mesh.
        const VkCullModeFlags cull = s.backfaceCulling || (p.flags & MatCullBack) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        if (cmd != cullCmd || cull != cullMode)
        {
            vkCmdSetCullMode(cmd, cull);
            cullCmd = cmd;
            cullMode = cull;
        }
        vkCmdPushConstants(cmd, meshLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &g.vertices.buffer, &offset);
        vkCmdBindIndexBuffer(cmd, g.indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        const uint32_t first = std::min(sec.firstIndex, g.indexCount);
        vkCmdDrawIndexed(cmd, std::min(sec.indexCount, g.indexCount - first), count, first, 0, 0);
        ++frameMeshDraws;
        frameMeshInstances += count;
    }

    /** Where the opaque sections of a pass record into secondary command buffers, and with what. */
    struct ChunkPass
    {
        VkFormat color = VK_FORMAT_UNDEFINED;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        VkRenderingFlags flags = 0; // of the rendering pass that executes them, less the secondary contents bit
        VkExtent2D extent{};
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipeline wirePipeline = VK_NULL_HANDLE; // for batches that draw their wire in the shader; null draws them plain
        bool shaded = false; // each section with the variant that suits it (opaquePipeline), not pipeline for all
        VkDescriptorSet aoSet = VK_NULL_HANDLE;
        glm::mat4 viewProj{1.0f};
        size_t firstChunk = 0; // into Frame::chunks, so passes of one frame never share a buffer
        VkRect2D scissor{};    // empty for the whole extent
    };
    static constexpr size_t kChunkSections = 1024; // sections per worker below which recording stays on this thread
    static constexpr size_t kMaxChunks = 16;

    /** Enough opaque sections that recording them on worker threads beats doing it here. LILA_VK_NO_CHUNKS turns it off. */
    bool chunked() const
    {
        return frameInstanceAddress && frameRecords->size() >= 2 * kChunkSections && std::getenv("LILA_VK_NO_CHUNKS") == nullptr;
    }

    /**
     * Records the frame's opaque section records on worker threads, in order, one secondary command buffer per slice:
     * executed in sequence they draw exactly what emitSection would. Translucent sections are left to the caller.
     */
    std::vector<VkCommandBuffer> recordChunks(Frame& f, const FrameState& s, const ChunkPass& pass)
    {
        LILA_ZONE();
        const std::vector<SectionRecord>& records = *frameRecords;
        const size_t count = std::clamp<size_t>(records.size() / kChunkSections, 1, kMaxChunks);
        while (f.chunks.size() < pass.firstChunk + count)
        {
            if (!spareChunks.empty())
            {
                f.chunks.push_back(spareChunks.back());
                spareChunks.pop_back();
                continue;
            }
            Frame::Chunk& c = f.chunks.emplace_back();
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            pci.queueFamilyIndex = vk.queueFamily;
            vkCreateCommandPool(vk.device, &pci, nullptr, &c.pool);
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = c.pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
            ai.commandBufferCount = 1;
            vkAllocateCommandBuffers(vk.device, &ai, &c.cmd);
        }
        VkCommandBufferInheritanceRenderingInfo rendering{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO};
        rendering.flags = pass.flags;
        rendering.colorAttachmentCount = pass.color == VK_FORMAT_UNDEFINED ? 0 : 1;
        rendering.pColorAttachmentFormats = &pass.color;
        rendering.depthAttachmentFormat = kDepthFormat;
        rendering.rasterizationSamples = pass.samples;
        VkCommandBufferInheritanceInfo inherit{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
        inherit.pNext = &rendering;
        const VkCullModeFlags cull = s.backfaceCulling ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        const VkViewport viewport{0, 0, float(pass.extent.width), float(pass.extent.height), 0, 1};
        const VkRect2D scissor = pass.scissor.extent.width ? pass.scissor : VkRect2D{{0, 0}, pass.extent};
        std::vector<VkCommandBuffer> out(count);
        std::vector<std::pair<uint64_t, uint64_t>> counts(count); // draws, placements
        tbb::parallel_for(size_t(0), count, [&](size_t c) {
            LILA_ZONE_N("Record section chunk");
            const Frame::Chunk& chunk = f.chunks[pass.firstChunk + c];
            vkResetCommandPool(vk.device, chunk.pool, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
            bi.pInheritanceInfo = &inherit;
            VkCommandBuffer cmd = chunk.cmd;
            vkBeginCommandBuffer(cmd, &bi);
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            vkCmdSetCullMode(cmd, cull);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pass.pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 2, 1, &pass.aoSet, 0, nullptr);
            VkPipeline bound = pass.pipeline;
            VkDescriptorSet boundSet = VK_NULL_HANDLE;
            auto& [draws, placements] = counts[c];
            const size_t begin = records.size() * c / count, end = records.size() * (c + 1) / count;
            for (size_t i = begin; i < end; ++i)
            {
                const SectionRecord& r = records[i];
                if (r.translucent)
                    continue;
                const DrawBatch& b = frameBatches.shaded[r.batch];
                const bool wire = pass.wirePipeline && b.wire && r.mesh->edgeMask.address;
                const VkPipeline want = pass.shaded ? opaquePipeline(r, wire) : pass.pipeline;
                if (want != bound)
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = want);
                if (r.set != boundSet)
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 1, 1, &(boundSet = r.set), 0, nullptr);
                MeshPush p = r.push;
                p.viewProj = pass.viewProj;
                vkCmdPushConstants(cmd, meshLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
                const GpuMesh& g = *r.mesh;
                VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &g.vertices.buffer, &offset);
                vkCmdBindIndexBuffer(cmd, g.indices.buffer, 0, VK_INDEX_TYPE_UINT32);
                const uint32_t first = std::min(r.section.firstIndex, g.indexCount);
                vkCmdDrawIndexed(cmd, std::min(r.section.indexCount, g.indexCount - first), b.count, first, 0, 0);
                ++draws;
                placements += b.count;
            }
            vkEndCommandBuffer(cmd);
            out[c] = cmd;
        });
        for (const auto& [draws, placements] : counts)
        {
            frameMeshDraws += draws;
            frameMeshInstances += placements;
        }
        return out;
    }

    /**
     * With chunks (the frame to record them in), the caller began the pass suspending: the opaque sections record on
     * worker threads and run in a resumed instance of it, and the rest continue in a third, which leaves ri's flags clear.
     */
    void drawMeshes(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj, VkDescriptorSet aoSet, uint32_t heightPx,
                    Frame* chunks = nullptr, VkRenderingInfo* ri = nullptr)
    {
        LILA_ZONE();

        if (chunks)
        {
            ChunkPass pass;
            pass.color = sceneFormat;
            pass.samples = vk.msaa;
            pass.flags = VK_RENDERING_RESUMING_BIT | VK_RENDERING_SUSPENDING_BIT;
            pass.extent = ri->renderArea.extent;
            pass.pipeline = meshPipeline;
            pass.wirePipeline = meshWirePipeline;
            pass.shaded = true;
            pass.aoSet = aoSet;
            pass.viewProj = viewProj;
            pass.firstChunk = kMaxChunks;
            const std::vector<VkCommandBuffer> recorded = recordChunks(*chunks, s, pass);
            vkCmdEndRendering(cmd);
            ri->flags = pass.flags | VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
            vkCmdBeginRendering(cmd, ri);
            vkCmdExecuteCommands(cmd, uint32_t(recorded.size()), recorded.data());
            vkCmdEndRendering(cmd);
            ri->flags = VK_RENDERING_RESUMING_BIT;
            vkCmdBeginRendering(cmd, ri);
            ri->flags = 0;
            const VkViewport viewport{0, 0, float(pass.extent.width), float(pass.extent.height), 0, 1};
            const VkRect2D scissor{{0, 0}, pass.extent};
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            cullCmd = VK_NULL_HANDLE;
        }
        if (s.meshes.empty() || !meshPipeline)
            return;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 2, 1, &aoSet, 0, nullptr);

        struct Pending
        {
            SectionRecord* record;
            uint32_t instance; // translucent placements sort individually
            float distance;
        };
        std::vector<Pending> translucent;
        VkDescriptorSet boundSet = VK_NULL_HANDLE;
        VkPipeline bound = meshPipeline;
        auto use = [&](VkPipeline p) {
            if (p && p != bound)
            {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = p);
                cullCmd = VK_NULL_HANDLE;
            }
        };
        cullCmd = VK_NULL_HANDLE;

        for (SectionRecord& r : *frameRecords)
        {
            const DrawBatch& b = frameBatches.shaded[r.batch];
            const bool wire = b.wire && r.mesh->edgeMask.address && meshWirePipeline;
            if (chunks && !r.translucent)
                continue;
            if (s.xray || r.translucent)
            {
                const glm::vec4 centre((b.draw->mesh->boundsMin + b.draw->mesh->boundsMax) * 0.5f, 1.0f);
                for (uint32_t i = 0; i < b.count; ++i)
                {
                    const glm::vec3 c(frameBatches.instances[b.first + i].world * centre);
                    translucent.push_back({&r, b.first + i, glm::length(c - glm::vec3(s.eye))});
                }
                continue;
            }
            use(opaquePipeline(r, wire));
            emitSection(cmd, s, r.push, r.set, *r.mesh, r.section, b.count, viewProj, boundSet);
        }
        // Translucency after everything opaque, far to near, testing depth without writing it.
        if (!translucent.empty() && meshBlendPipeline)
        {
            std::ranges::stable_sort(translucent, [](const Pending& a, const Pending& b) { return a.distance > b.distance; });
            for (const Pending& t : translucent)
            {
                SectionRecord& r = *t.record;
                use(frameBatches.shaded[r.batch].wire && r.mesh->edgeMask.address && meshWireBlendPipeline ? meshWireBlendPipeline : meshBlendPipeline);
                MeshPush p = r.push;
                p.firstInstance = t.instance;
                emitSection(cmd, s, p, r.set, *r.mesh, r.section, 1, viewProj, boundSet);
            }
        }
        evictTextures();

        if (!wiresAfterTaa(s))
            drawWires(cmd, s, viewProj, heightPx, false);
        else
            for (const DrawBatch& b : frameBatches.wire)
                gpuMesh(b.draw->mesh); // marks it used, so the eviction below keeps it for the frame pass
        evictMeshes();
    }

    /** Whether a mesh's bounds hold every point it draws: live points and displacement move past them. */
    static bool boundsHold(const RenderMesh& m) { return !m.dynamic && !m.shareVertices && m.displaceDirs.empty(); }

    /**
     * The pixels a batch's placements can cover, as {min, max}, empty when off screen. The whole view when that isn't
     * known from bounds, or would take longer to work out than it saves.
     */
    glm::vec4 batchRect(const DrawBatch& b, const glm::mat4& viewProj, VkExtent2D extent) const
    {
        constexpr uint32_t kMaxPlacements = 256;
        constexpr float kMargin = 4.0f; // pixels, for the line width and the jitter
        const glm::vec2 size(float(extent.width), float(extent.height));
        const glm::vec4 whole(0.0f, 0.0f, size);
        const RenderMesh& mesh = *b.draw->mesh;
        if (b.count > kMaxPlacements || !boundsHold(mesh))
            return whole;
        glm::vec2 lo(FLT_MAX), hi(-FLT_MAX);
        for (uint32_t i = 0; i < b.count; ++i)
        {
            const glm::mat4 mvp = viewProj * frameBatches.instances[b.first + i].world;
            for (int c = 0; c < 8; ++c)
            {
                const glm::vec4 p = mvp * glm::vec4((c & 1) ? mesh.boundsMax.x : mesh.boundsMin.x, (c & 2) ? mesh.boundsMax.y : mesh.boundsMin.y,
                                                    (c & 4) ? mesh.boundsMax.z : mesh.boundsMin.z, 1.0f);
                if (p.w <= 1e-4f)
                    return whole;
                const glm::vec2 px = (glm::vec2(p) / p.w * 0.5f + 0.5f) * size;
                lo = glm::min(lo, px);
                hi = glm::max(hi, px);
            }
        }
        lo = glm::max(lo - kMargin, glm::vec2(0.0f));
        hi = glm::min(hi + kMargin, size);
        return glm::all(glm::lessThan(lo, hi)) ? glm::vec4(lo, hi) : glm::vec4(0.0f);
    }

    /**
     * Redraws the scene's depth without the temporal jitter where wires show, for the frame pass to test them against.
     * Along a silhouette the surface falls away so steeply that the jitter alone flips the depth test, and the wire there
     * would flicker frame to frame. target is the scene pass's depth, as an attachment; the rest of it keeps the jitter.
     */
    void recordSteadyDepth(VkCommandBuffer cmd, Frame& f, const FrameState& s, const glm::dmat4& viewProjD, VkExtent2D extent, VkImage image, VkImageView target)
    {
        if (!meshDepthPipeline || !frameInstanceAddress || s.xray)
            return;
        const glm::mat4 viewProj(viewProjD);
        glm::vec4 rect(FLT_MAX, FLT_MAX, 0.0f, 0.0f);
        for (const DrawBatch& b : frameBatches.wire)
            if (b.draw->flags & (DrawShaded | DrawWireDepth))
                if (const glm::vec4 r = batchRect(b, viewProj, extent); r.z > r.x)
                    rect = glm::vec4(glm::min(glm::vec2(rect), glm::vec2(r)), glm::max(glm::vec2(rect.z, rect.w), glm::vec2(r.z, r.w)));
        if (rect.z <= rect.x || rect.w <= rect.y)
            return;
        LILA_ZONE();
        const glm::ivec2 lo(glm::floor(glm::vec2(rect))), hi(glm::ceil(glm::vec2(rect.z, rect.w)));
        const VkRect2D scissor{{lo.x, lo.y}, {uint32_t(hi.x - lo.x), uint32_t(hi.y - lo.y)}};

        std::vector<uint8_t> shows(frameBatches.shaded.size());
        for (size_t i = 0; i < shows.size(); ++i)
        {
            const glm::vec4 r = batchRect(frameBatches.shaded[i], viewProj, extent);
            shows[i] = r.x < rect.z && r.z > rect.x && r.y < rect.w && r.w > rect.y;
        }
        const size_t sections = size_t(std::ranges::count_if(*frameRecords, [&](const SectionRecord& r) { return !r.translucent && shows[r.batch]; }));
        const bool chunks = chunked() && sections >= 2 * kChunkSections;

        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto depthAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        auto settle = [&] {
            barrier(cmd, image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, depthStage, depthAccess, depthStage,
                    depthAccess, VK_IMAGE_ASPECT_DEPTH_BIT);
        };
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth.imageView = target;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, extent};
        ri.layerCount = 1;
        ri.pDepthAttachment = &depth;

        settle();
        vkCmdBeginRendering(cmd, &ri);
        const VkViewport viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        VkClearAttachment clear{VK_IMAGE_ASPECT_DEPTH_BIT, 0, {}};
        clear.clearValue.depthStencil = {0.0f, 0}; // reversed-Z
        const VkClearRect clearRect{scissor, 0, 1};
        vkCmdClearAttachments(cmd, 1, &clear, 1, &clearRect);
        drawHeightfields(cmd, s, viewProj, whiteAoSet, HeightfieldPass::Depth);
        if (!chunks)
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshDepthPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 0, 1, &envSet, 0, nullptr);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, meshLayout, 2, 1, &whiteAoSet, 0, nullptr);
            cullCmd = VK_NULL_HANDLE;
            VkDescriptorSet boundSet = VK_NULL_HANDLE;
            for (SectionRecord& r : *frameRecords)
                if (!r.translucent && shows[r.batch])
                    emitSection(cmd, s, r.push, r.set, *r.mesh, r.section, frameBatches.shaded[r.batch].count, viewProj, boundSet);
        }
        drawStrands(cmd, s, viewProj, extent.height, strandsDepthPipeline);
        drawClouds(cmd, f, s, viewProjD, cloudDepthPipeline);
        if (splatSteadyPipeline && !s.splats.empty())
            drawSplatsWith(cmd, s, viewProjD, extent, splatSteadyPipeline);
        vkCmdEndRendering(cmd);
        settle();
        if (chunks)
        {
            ChunkPass pass;
            pass.samples = vk.msaa;
            pass.flags = 0;
            pass.extent = extent;
            pass.pipeline = meshDepthPipeline;
            pass.aoSet = whiteAoSet;
            pass.viewProj = viewProj;
            pass.firstChunk = 2 * kMaxChunks; // after the prepass's and the scene's
            pass.scissor = scissor;
            const std::vector<VkCommandBuffer> recorded = recordChunks(f, s, pass);
            ri.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
            vkCmdBeginRendering(cmd, &ri);
            vkCmdExecuteCommands(cmd, uint32_t(recorded.size()), recorded.data());
            vkCmdEndRendering(cmd);
            settle();
        }
        cullCmd = VK_NULL_HANDLE;
    }

    /** The frame's wire batches: with the scene, or in the frame pass (display space) after temporal AA. */
    void drawWires(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj, uint32_t heightPx, bool framePass)
    {
        const VkPipeline shadedPipeline = framePass ? wireFramePipeline : wirePipeline;
        const VkPipeline xrayPipeline = framePass ? wireXrayFramePipeline : wireXrayPipeline;
        if (!shadedPipeline || !xrayPipeline || !frameInstanceAddress)
            return;
        for (const DrawBatch& b : frameBatches.wire)
        {
            const MeshDraw& d = *b.draw;
            WirePush p;
            p.viewProj = viewProj;
            p.eye = glm::vec4(glm::vec3(s.eye), std::max(d.drawOffset, 0.0f));
            bool shaded = d.flags & (DrawShaded | DrawWireDepth);
            if (shaded)
                p.depthPull = depthPull(s.proj, heightPx, kLinePullPixels + 0.5 * lineWidth(d.wireWidth));
            p.depthPull.z = framePass ? -1.0f : s.gamma;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shaded ? shadedPipeline : xrayPipeline);
            drawWireBatch(cmd, b, p);
        }
    }

    void drawWireBatch(VkCommandBuffer cmd, const DrawBatch& b, WirePush& p)
    {
        GpuMesh* g = gpuMesh(b.draw->mesh);
        p.instances = frameInstanceAddress;
        p.firstInstance = b.first;
        vkCmdSetLineWidth(cmd, lineWidth(b.draw->wireWidth));
        vkCmdPushConstants(cmd, wireLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &g->edges.buffer, &offset);
        if (g->edgeIndexCount)
        {
            vkCmdBindIndexBuffer(cmd, g->edgeIndices.buffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, g->edgeIndexCount, b.count, 0, 0, 0);
        }
        else
            vkCmdDraw(cmd, g->edgePointCount, b.count, 0, 0);
    }

    /**
     * Wire pixels that landed on empty background get a depth just off the far plane, so behind image planes, which take
     * only what nothing covers, leave them showing.
     */
    void drawWireCover(VkCommandBuffer cmd, const glm::mat4& viewProj)
    {
        if (!wireCoverPipeline || !frameInstanceAddress || frameBatches.wire.empty())
            return;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, wireCoverPipeline);
        for (const DrawBatch& b : frameBatches.wire)
        {
            WirePush p;
            p.viewProj = viewProj;
            p.depthPull = glm::vec4(0.0f, 1e-6f, 0.0f, 0.0f);
            drawWireBatch(cmd, b, p);
        }
    }

    /**
     * Thins the frame's dense dot clouds to their nearest point per screen cell, ahead of the passes that draw them: a
     * dot covers its cell, so millions of points become about one per cell and draw in a fraction of the time.
     */
    /** viewProj (relative to renderOrigin) for points relative to the cloud's own origin. */
    static glm::mat4 cloudViewProj(const glm::mat4& viewProj, const PointCloud& cloud, const glm::dvec3& renderOrigin)
    {
        return glm::mat4(glm::dmat4(viewProj) * glm::translate(glm::dmat4(1.0), cloud.origin - renderOrigin));
    }

    void cullPoints(VkCommandBuffer cmd, Frame& f, const FrameState& s, const glm::mat4& viewProj, VkExtent2D extent)
    {
        frameCulledPoints.assign(s.points.size(), -1);
        if (!pointsNearestPipeline || !pointsKeepPipeline || extent.width == 0 || extent.height == 0)
            return;
        LILA_ZONE();
        constexpr uint32_t kMinPoints = 200'000, kMaxClouds = 4, kGroups = 65535 * 256;
        std::vector<std::pair<size_t, const GpuPoints*>> clouds;
        uint32_t cellPx = 0;
        for (size_t i = 0; i < s.points.size() && clouds.size() < kMaxClouds; ++i)
        {
            const PointDraw& d = s.points[i];
            auto it = d.cloud ? pointCache.find(d.cloud->key) : pointCache.end();
            if (it == pointCache.end() || !it->second.address || it->second.count < kMinPoints || it->second.count > kGroups)
                continue;
            clouds.emplace_back(i, &it->second);
            // Half the smaller dot: neighbouring kept dots still overlap, so a dense surface stays solid.
            cellPx = std::max(cellPx, uint32_t(std::max(1.0f, std::floor(std::min(d.size, d.selectedSize) * 0.5f))));
        }
        if (clouds.empty())
            return;
        const uint32_t across = (extent.width + cellPx - 1) / cellPx, down = (extent.height + cellPx - 1) / cellPx;
        const VkDeviceSize cells = VkDeviceSize(across) * down;
        auto ensure = [&](compute::Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage) {
            if (b.size >= bytes)
                return true;
            compute::destroy(vk, b);
            try
            {
                b = compute::makeBuffer(vk, bytes, usage, compute::Host::None);
                return true;
            }
            catch (const std::exception& e)
            {
                log::error("render: {}", e.what());
                return false;
            }
        };
        const VkDeviceSize n = clouds.size();
        if (!ensure(f.pointCells, n * cells * 2 * sizeof(uint32_t), 0) ||
            !ensure(f.pointOut, n * cells * sizeof(PointVertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ||
            !ensure(f.pointArgs, n * sizeof(VkDrawIndirectCommand), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT))
            return;

        vkCmdFillBuffer(cmd, f.pointCells.buffer, 0, n * cells * 2 * sizeof(uint32_t), 0);
        std::vector<VkDrawIndirectCommand> args(clouds.size(), VkDrawIndirectCommand{0, 1, 0, 0});
        vkCmdUpdateBuffer(cmd, f.pointArgs.buffer, 0, args.size() * sizeof(VkDrawIndirectCommand), args.data());
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                      VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        auto run = [&](VkPipeline pipeline) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            for (size_t k = 0; k < clouds.size(); ++k)
            {
                PointsCullPush p;
                p.viewProj = cloudViewProj(viewProj, *s.points[clouds[k].first].cloud, s.renderOrigin);
                p.grid = glm::uvec4(across, down, cellPx, clouds[k].second->count);
                p.viewport = glm::vec4(float(extent.width), float(extent.height), 0.0f, 0.0f);
                p.points = clouds[k].second->address;
                p.cells = f.pointCells.address + k * cells * 2 * sizeof(uint32_t);
                p.out = f.pointOut.address + k * cells * sizeof(PointVertex);
                p.args = f.pointArgs.address + k * sizeof(VkDrawIndirectCommand);
                vkCmdPushConstants(cmd, pointsCullLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
                vkCmdDispatch(cmd, (clouds[k].second->count + 255) / 256, 1, 1);
            }
        };
        run(pointsNearestPipeline);
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                      VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        run(pointsKeepPipeline);
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                      VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
        for (size_t k = 0; k < clouds.size(); ++k)
            frameCulledPoints[clouds[k].first] = int(k);
        frameCullCells = cells;
    }
    VkDeviceSize frameCullCells = 0;

    VkDeviceAddress addressOf(const AllocatedBuffer& b) const
    {
        VkBufferDeviceAddressInfo bai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        bai.buffer = b.buffer;
        return vkGetBufferDeviceAddress(vk.device, &bai);
    }

    /**
     * A strand cloud on the GPU: its layout once (segments, strands), its points whenever a new cloud on that layout comes
     * (the old points buffer goes with this frame's staging, freed once the frames that read it are done).
     */
    void uploadStrands(VkCommandBuffer cmd, Frame& f, const StrandCloud& cloud, const std::shared_ptr<const StrandCloud>& keep)
    {
        constexpr VkBufferUsageFlags kRead = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        const StrandLayout& layout = *cloud.layout;
        auto [it, made] = strandCache.try_emplace(layout.key);
        GpuStrands& g = it->second;
        if (made)
        {
            g.segments = deviceBuffer(cmd, f, layout.segments.data(), layout.segments.size() * sizeof(glm::uvec2), kRead);
            g.strands = deviceBuffer(cmd, f, layout.strands.data(), layout.strands.size() * sizeof(glm::uvec4), kRead);
            g.count = uint32_t(layout.segments.size());
        }
        if (made || g.pointsKey != cloud.key)
        {
            if (g.points.buffer)
                f.staging.push_back(g.points);
            if (g.header.buffer)
                f.staging.push_back(g.header);
            g.points = deviceBuffer(cmd, f, cloud.points.data(), cloud.points.size() * sizeof(glm::vec4), kRead);
            const VkDeviceAddress header[3] = {addressOf(g.points), addressOf(g.segments), addressOf(g.strands)};
            g.header = deviceBuffer(cmd, f, header, sizeof(header), kRead);
            g.pointsKey = cloud.key;
        }
        g.keep = keep;
    }

    /** The frame's point cloud chunks not on the GPU yet, up to kCloudUploadBytes; the rest come in later frames. */
    void uploadChunks(VkCommandBuffer cmd, Frame& f, const FrameState& s)
    {
        if (s.pointClouds.empty())
            return;
        LILA_ZONE();
        size_t uploaded = 0;
        constexpr VkBufferUsageFlags kRead = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        for (const PointCloudDraw& d : s.pointClouds)
            for (const PointCloudDraw::Chunk& c : d.chunks)
            {
                if (!c.points || !c.points->count || chunkCache.contains(c.points->key))
                    continue;
                const size_t bytes = c.points->words.size() * sizeof(uint32_t);
                if (uploaded + bytes > kCloudUploadBytes && uploaded > 0)
                    return;
                GpuChunk g;
                g.buffer = deviceBuffer(cmd, f, c.points->words.data(), bytes, kRead);
                g.address = addressOf(g.buffer);
                g.count = c.points->count;
                g.bytes = bytes;
                g.keep = c.points;
                g.lastUsed = frameCounter;
                chunkBytes += bytes;
                uploaded += bytes;
                chunkCache.emplace(c.points->key, std::move(g));
            }
    }

    /** The frame's splat buffers and draw orders not on the GPU yet; a splat buffer goes up whole. */
    void uploadSplats(VkCommandBuffer cmd, Frame& f, const FrameState& s)
    {
        if (s.splats.empty())
            return;
        LILA_ZONE();
        constexpr VkBufferUsageFlags kRead = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        auto upload = [&](uint64_t key, const std::vector<uint32_t>& words, const std::shared_ptr<const void>& keep, bool transient) {
            if (words.empty() || chunkCache.contains(key))
                return;
            GpuChunk g;
            g.bytes = words.size() * sizeof(uint32_t);
            g.buffer = deviceBuffer(cmd, f, words.data(), g.bytes, kRead);
            g.address = addressOf(g.buffer);
            g.count = uint32_t(words.size());
            g.keep = keep;
            g.lastUsed = frameCounter;
            g.transient = transient;
            chunkBytes += g.bytes;
            chunkCache.emplace(key, std::move(g));
        };
        for (const SplatDraw& d : s.splats)
        {
            if (!d.splats || !d.order)
                continue;
            upload(d.splats->key, d.splats->words, d.splats, false);
            upload(d.order->key, d.order->index, d.order, true);
        }
    }

    /** Gaussian splats in the scene pass (splat.slang), after everything opaque: blended back to front, then their opaque cores into depth. */
    void drawSplats(VkCommandBuffer cmd, const FrameState& s, const glm::dmat4& viewProj, VkExtent2D extent)
    {
        if (!splatPipeline || s.splats.empty())
            return;
        LILA_ZONE();
        for (VkPipeline pipeline : {splatPipeline, splatDepthPipeline})
            if (pipeline)
                drawSplatsWith(cmd, s, viewProj, extent, pipeline);
    }

    void drawSplatsWith(VkCommandBuffer cmd, const FrameState& s, const glm::dmat4& viewProj, VkExtent2D extent, VkPipeline pipeline)
    {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        const bool ortho = s.proj[3][3] != 0.0;
        for (const SplatDraw& d : s.splats)
        {
            auto data = d.splats ? chunkCache.find(d.splats->key) : chunkCache.end();
            auto order = d.order ? chunkCache.find(d.order->key) : chunkCache.end();
            if (data == chunkCache.end() || order == chunkCache.end() || d.order->index.empty())
                continue;
            data->second.lastUsed = order->second.lastUsed = frameCounter;
            const glm::mat4 rel = relativeTo(d.world, s.renderOrigin);
            SplatPush p;
            p.mvp = glm::mat4(viewProj * glm::dmat4(rel));
            p.toView = glm::mat4(s.view * glm::dmat4(rel));
            p.focal = glm::vec4(float(s.proj[0][0]) * 0.5f * float(extent.width), float(s.proj[1][1]) * 0.5f * float(extent.height), float(extent.width),
                                float(extent.height));
            const glm::dvec3 eyeLocal = glm::dvec3(glm::inverse(d.world) * glm::dvec4(s.eye + s.renderOrigin, 1.0));
            p.eyeLocal = glm::vec4(glm::vec3(eyeLocal), d.splatScale);
            p.tint = glm::vec4(d.tint, glm::any(glm::greaterThan(d.tint, glm::vec3(0.0f))) ? 0.35f : 0.0f);
            p.splats = data->second.address;
            p.order = order->second.address;
            p.stride = d.splats->stride;
            p.shDegree = uint32_t(d.splats->shDegree);
            p.ortho = ortho ? 1u : 0u;
            p.gamma = s.gamma;
            vkCmdPushConstants(cmd, splatLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
            vkCmdDraw(cmd, 6, uint32_t(d.order->index.size()), 0, 0);
        }
    }

    /** Streamed point clouds in the scene pass (pointcloud.slang): each resident chunk as points, through its cube. */
    void drawClouds(VkCommandBuffer cmd, Frame& f, const FrameState& s, const glm::dmat4& viewProj, VkPipeline pipeline)
    {
        if (!pipeline || s.pointClouds.empty())
            return;
        LILA_ZONE();
        size_t clipCount = 0;
        for (const PointCloudDraw& d : s.pointClouds)
            clipCount += std::min<size_t>(d.clips.size(), 8);
        const size_t bytes = std::max<size_t>(clipCount, 1) * sizeof(glm::mat4);
        if (f.cloudClips.size < bytes)
        {
            compute::destroy(vk, f.cloudClips);
            f.cloudClips = compute::makeBuffer(vk, std::max<size_t>(bytes * 2, 64 * sizeof(glm::mat4)), 0, compute::Host::Write);
        }
        auto* clips = static_cast<glm::mat4*>(f.cloudClips.mapped);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        const float* range = vk.properties.limits.pointSizeRange;
        const float maxSize = vk.largePoints ? range[1] : 1.0f;
        const glm::dmat4 fromRelative = glm::translate(glm::dmat4(1.0), s.renderOrigin);
        size_t clipAt = 0;
        for (const PointCloudDraw& d : s.pointClouds)
        {
            // Clip boxes and elevation work on eye-relative world positions, which the shader has as toCloud's output.
            const size_t n = std::min<size_t>(d.clips.size(), 8);
            for (size_t k = 0; k < n; ++k)
                clips[clipAt + k] = glm::mat4(d.clips[k] * fromRelative);
            const double up = d.upAxis == 2 ? s.renderOrigin.z : s.renderOrigin.y;
            CloudPush p;
            p.color = glm::vec4(d.color, std::clamp(d.pointSize, range[0], maxSize));
            p.tint = glm::vec4(d.tint, glm::any(glm::greaterThan(d.tint, glm::vec3(0.0f))) ? 0.35f : 0.0f);
            p.elevation = glm::vec4(float(d.upAxis), float(double(d.elevation.x) - up), 1.0f / std::max(d.elevation.y - d.elevation.x, 1e-3f), s.exposure);
            p.clips = n ? f.cloudClips.address + clipAt * sizeof(glm::mat4) : 0;
            p.clipCount = uint32_t(n);
            p.clipMode = uint32_t(d.clipMode);
            p.colorMode = uint32_t(d.colorMode);
            p.edl = d.edl;
            clipAt += n;
            for (const PointCloudDraw::Chunk& c : d.chunks)
            {
                auto it = c.points ? chunkCache.find(c.points->key) : chunkCache.end();
                if (it == chunkCache.end())
                    continue;
                it->second.lastUsed = frameCounter;
                // The chunk's cube in double, relative to the eye, then float: exact wherever the cloud is.
                const glm::dmat4 cube = glm::translate(glm::dmat4(1.0), c.min) * glm::scale(glm::dmat4(1.0), glm::dvec3(c.size / 65535.0));
                const glm::mat4 rel = relativeTo(d.world * cube, s.renderOrigin);
                p.mvp = glm::mat4(viewProj * glm::dmat4(rel));
                p.toCloud = rel;
                p.points = it->second.address;
                vkCmdPushConstants(cmd, cloudLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
                vkCmdDraw(cmd, it->second.count, 1, 0, 0);
            }
        }
        vmaFlushAllocation(vk.allocator, f.cloudClips.alloc, 0, VK_WHOLE_SIZE);
    }

    /** The clouds alone into v.cloudColor and v.cloudDepth (single-sampled), left readable for the eye-dome lighting pass. */
    void recordCloudTarget(VkCommandBuffer cmd, Frame& f, Viewport& v, const FrameState& s, const glm::dmat4& viewProj)
    {
        LILA_ZONE();
        constexpr auto colorStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto colorWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        constexpr auto depthStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto depthAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        constexpr auto fragmentStage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto sampledRead = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        barrier(cmd, v.cloudColor.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, fragmentStage, 0, colorStage, colorWrite,
                VK_IMAGE_ASPECT_COLOR_BIT);
        barrier(cmd, v.cloudDepth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, fragmentStage, 0, depthStage, depthAccess,
                VK_IMAGE_ASPECT_DEPTH_BIT);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = v.cloudColor.view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth.imageView = v.cloudDepth.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil = {0.0f, 0}; // reversed-Z
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, v.extent};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        ri.pDepthAttachment = &depth;
        vkCmdBeginRendering(cmd, &ri);
        const VkViewport viewport{0, 0, float(v.extent.width), float(v.extent.height), 0, 1};
        const VkRect2D scissor{{0, 0}, v.extent};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        drawClouds(cmd, f, s, viewProj, cloudTargetPipeline);
        vkCmdEndRendering(cmd);
        barrier(cmd, v.cloudColor.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, colorStage, colorWrite,
                fragmentStage, sampledRead, VK_IMAGE_ASPECT_COLOR_BIT);
        barrier(cmd, v.cloudDepth.image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depthStage, depthAccess,
                fragmentStage, sampledRead, VK_IMAGE_ASPECT_DEPTH_BIT);
    }

    /** In the scene pass: the clouds from their own target, shaded by eye-dome lighting, at their own depth. */
    void drawEdl(VkCommandBuffer cmd, Viewport& v, const FrameState& s)
    {
        LILA_ZONE();
        EdlPush p;
        p.invProj = glm::mat4(glm::inverse(s.proj));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, edlPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, edlLayout, 0, 1, &v.edlSet, 0, nullptr);
        vkCmdPushConstants(cmd, edlLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    /** Hair strands as ribbons in the scene pass (strands.slang), lit by a key light over the camera. */
    void drawStrands(VkCommandBuffer cmd, const FrameState& s, const glm::mat4& viewProj, uint32_t heightPx, VkPipeline pipeline)
    {
        if (!pipeline || s.strands.empty())
            return;
        LILA_ZONE();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        const bool ortho = s.proj[3][3] > 0.5;
        const glm::mat4 view(s.view);
        const glm::mat4 invView = glm::inverse(view);
        const glm::vec3 camUp(invView[1]), camForward(-glm::vec3(invView[2]));
        for (const StrandDraw& d : s.strands)
        {
            auto it = d.cloud && d.cloud->layout ? strandCache.find(d.cloud->layout->key) : strandCache.end();
            if (it == strandCache.end() || !it->second.count || it->second.pointsKey != d.cloud->key)
                continue;
            it->second.lastUsed = frameCounter;
            const glm::mat4 world = relativeTo(d.world, s.renderOrigin);
            const glm::mat4 inv = glm::inverse(world);
            StrandsPush p;
            p.mvp = viewProj * world;
            p.eye = ortho ? glm::vec4(glm::normalize(glm::vec3(inv * glm::vec4(camForward, 0.0f))), 1.0f) : glm::vec4(glm::vec3(inv * glm::vec4(glm::vec3(s.eye), 1.0f)), 0.0f);
            p.params = glm::vec4(d.keep, d.widthScale, s.exposure, float(heightPx) * std::abs(float(s.proj[1][1])) * 0.5f);
            const glm::uvec3 t = glm::uvec3(glm::clamp(d.tint, 0.0f, 1.0f) * 255.0f + 0.5f);
            const uint32_t tint = glm::any(glm::greaterThan(d.tint, glm::vec3(0.0f))) ? (t.r | t.g << 8 | t.b << 16 | 255u << 24) : 0u;
            p.upTint = glm::vec4(glm::normalize(glm::vec3(inv * glm::vec4(camUp, 0.0f))), glm::uintBitsToFloat(tint));
            p.header = addressOf(it->second.header);
            p.frame = uint32_t(frameCounter % 4096);
            p.rootShade = d.rootShade;
            vkCmdPushConstants(cmd, strandsLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
            vkCmdDraw(cmd, 6 * it->second.count, 1, 0, 0);
        }
    }

    void drawPoints(VkCommandBuffer cmd, Frame& f, const FrameState& s, const glm::mat4& viewProj, uint32_t heightPx)
    {
        if (!pointsPipeline || s.points.empty())
            return;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pointsPipeline);
        for (size_t i = 0; i < s.points.size(); ++i)
        {
            const PointDraw& d = s.points[i];
            auto it = d.cloud ? pointCache.find(d.cloud->key) : pointCache.end();
            if (it == pointCache.end())
                continue;
            it->second.lastUsed = frameCounter;
            PointsPush p;
            p.viewProj = cloudViewProj(viewProj, *d.cloud, s.renderOrigin);
            p.depthPull = depthPull(s.proj, heightPx, kLinePullPixels + 0.5 * std::max(d.size, d.selectedSize));
            for (int c = 0; c < 3; ++c)
                p.colors[c] = d.colors[c];
            const float* range = vk.properties.limits.pointSizeRange;
            const float maxSize = vk.largePoints ? range[1] : 1.0f;
            p.sizes = glm::vec4(std::clamp(d.size, range[0], maxSize), std::clamp(d.selectedSize, range[0], maxSize), 0.0f, 0.0f);
            vkCmdPushConstants(cmd, pointsLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(p), &p);
            if (const int k = i < frameCulledPoints.size() ? frameCulledPoints[i] : -1; k >= 0)
            {
                const VkDeviceSize offset = VkDeviceSize(k) * frameCullCells * sizeof(PointVertex);
                vkCmdBindVertexBuffers(cmd, 0, 1, &f.pointOut.buffer, &offset);
                vkCmdDrawIndirect(cmd, f.pointArgs.buffer, VkDeviceSize(k) * sizeof(VkDrawIndirectCommand), 1, sizeof(VkDrawIndirectCommand));
                continue;
            }
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &it->second.buffer.buffer, &offset);
            vkCmdDraw(cmd, it->second.count, 1, 0, 0);
        }
        evictPoints();
        heightfields.evict(vk, frameCounter);
    }

    /** One slice of a task; resets task when it finished or threw. */
    void runTaskSlice(std::unique_ptr<QueuedTask>& task)
    {
        LILA_ZONE();

        try
        {
            if (!task->step(vk))
                return;
            task->done.set_value();
        }
        catch (...)
        {
            task->done.set_exception(std::current_exception());
        }
        task.reset();
    }

    /** Whether the GPU has finished the last frame drawn for the view. */
    bool lastFrameDone(const Viewport& v) const
    {
        const Frame& last = v.frames[(v.frameIndex + kFramesInFlight - 1) % kFramesInFlight];
        return !last.fence || vkGetFenceStatus(vk.device, last.fence) == VK_SUCCESS;
    }

    /** A new state once its frame cap allows, or the next frame of an accumulation. */
    static bool due(const Viewport& v, std::chrono::steady_clock::time_point now)
    {
        return v.hasState && ((v.pending && now >= v.drawAt) || (v.converging && now >= v.convergeAt));
    }

    void loop()
    {
        LILA_THREAD_NAME("Render");
        std::unique_lock lock(mutex);
        auto ready = [&] {
            if (quit || !toRemove.empty())
                return true;
            // Captures wait out an environment build in flight, so they are lit like the views.
            if (!offscreenJobs.empty() && !envBusy)
                return true;
            if (!tasks.empty())
                return true;
            // A viewport with no frame state yet can't draw, and waking for it would spin with the mutex held.
            const auto now = std::chrono::steady_clock::now();
            for (auto& [id, v] : viewports)
                if (due(*v, now))
                    return true;
            return false;
        };
        auto nextWake = [&] {
            std::optional<std::chrono::steady_clock::time_point> next;
            auto consider = [&](std::chrono::steady_clock::time_point t) {
                if (!next || t < *next)
                    next = t;
            };
            for (auto& [id, v] : viewports)
            {
                if (!v->hasState)
                    continue;
                if (v->converging)
                    consider(v->convergeAt);
                if (v->pending)
                    consider(v->drawAt);
            }
            return next;
        };
        while (true)
        {
            // Big uploads leave big staging buffers, slow to free: they go once the GPU is done with them, while the
            // thread is idle, instead of in front of the next frame drawn into the same slot.
            const auto wake = nextWake();
            // A frame submitted under the cap is due later than this wait would end; wake to re-arm for its time.
            auto readyOrSooner = [&] {
                if (ready())
                    return true;
                const auto next = nextWake();
                return next && (!wake || *next < *wake);
            };
            if (reclaimStaging())
                cv.wait_for(lock, std::chrono::milliseconds(20), readyOrSooner);
            else if (wake)
                cv.wait_until(lock, *wake, readyOrSooner);
            else
                cv.wait(lock, readyOrSooner);
            if (quit)
                break;

            for (ViewportId id : toRemove)
                if (auto it = viewports.find(id); it != viewports.end())
                {
                    destroyViewport(*it->second);
                    viewports.erase(it);
                }
            if (!toRemove.empty())
            {
                toRemove.clear();
                removed.notify_all();
            }

            while (!offscreenJobs.empty() && !envBusy)
            {
                std::shared_ptr<OffscreenJob> job = offscreenJobs.front();
                std::unique_ptr<EnvironmentData> env = pollEnvironment(job->envPath());
                if (!env && envBusy)
                    break;
                offscreenJobs.pop_front();
                lock.unlock();
                if (env)
                    uploadEnvironment(*env);
                runOffscreen(*job);
                lock.lock();
                job->done = true;
                offscreenDone.notify_all();
            }

            if (!tasks.empty())
            {
                std::unique_ptr<QueuedTask> task = std::move(tasks.front());
                tasks.pop_front();
                lock.unlock();
                runTaskSlice(task);
                lock.lock();
                if (task)
                    tasks.push_back(std::move(task));
            }

            for (auto& [id, vp] : viewports)
            {
                Viewport& v = *vp;
                if (!due(v, std::chrono::steady_clock::now()))
                    continue;
                // While a stroke paints, a frame starts only once the last one has left the GPU: a queued one would hold
                // the next dabs back behind it. The thread stays free for their batch meanwhile.
                if (!v.offscreen && paint::strokeRecent() && !lastFrameDone(v))
                {
                    v.drawAt = v.convergeAt = std::chrono::steady_clock::now() + std::chrono::microseconds(500);
                    continue;
                }
                v.pending = false;
                v.converging = false;
                {
                    // Waits wake late on Windows, so frames keep to the cap's schedule instead of restarting it from
                    // each late wake, which would land well under the cap. A view idle for longer starts afresh.
                    const auto now = std::chrono::steady_clock::now();
                    const auto interval = frameInterval(v);
                    v.drawAt = now - v.drawAt < interval ? v.drawAt + interval : now + interval;
                }
                if (!v.surface)
                {
                    v.surface = createSurface(vk.instance, v.window);
                    if (v.surface && !canPresent(v.surface))
                    {
                        log::error("render: the GPU's graphics queue can't present to this window");
                        vkDestroySurfaceKHR(vk.instance, v.surface, nullptr);
                        v.surface = VK_NULL_HANDLE;
                    }
                    if (v.surface)
                    {
                        initFrames(v);
                        // The main thread can be busy for a while after the window shows; until the first frame the window would show white.
                        if (v.state)
                            fillWindow(v.window, v.state->background.r, v.state->background.g, v.state->background.b);
                    }
                }
                if (!v.surface)
                    continue;
                std::unique_ptr<EnvironmentData> env = pollEnvironment(v.state->envPath);
                // Until the first environment arrives there is nothing to light with; the worker re-queues every viewport.
                if (!env && !envLoaded)
                {
                    // The pipelines build meanwhile, so the first frame waits on whichever takes longer, not both.
                    if (pipelineFormat == VK_FORMAT_UNDEFINED)
                        if (const std::optional<VkSurfaceFormatKHR> f = surfaceFormat(v.surface))
                        {
                            lock.unlock();
                            createPipelines(f->format);
                            lock.lock();
                        }
                    continue;
                }
                takeLatest(v);
                v.renderingSerial = v.submitted;
                lock.unlock();
                if (env)
                    uploadEnvironment(*env);
                auto latch = [&](std::shared_ptr<FrameState>& latest) {
                    std::scoped_lock relock(mutex);
                    // A new environment or sample count needs the setup that ran before the wait, so it waits a frame.
                    if (v.pending && v.state->envPath == latest->envPath && v.state->msaaSamples == latest->msaaSamples)
                    {
                        takeLatest(v);
                        v.renderingSerial = v.submitted;
                        v.pending = false;
                    }
                };
                bool retry = render(v, v.drawing, latch);
                if (std::exchange(v.acquireLater, false))
                {
                    lock.lock();
                    v.pending = true;
                    v.drawAt = std::chrono::steady_clock::now() + std::chrono::microseconds(500);
                    continue;
                }
                paint::framePresented();
                LILA_FRAME_MARK();
                plotFrame(v.timing);
                lock.lock();
                ++v.timing.frames;
                v.stats = v.timing;
                if (retry && v.retries++ < 3)
                {
                    v.pending = true;
                    v.drawAt = {};
                }
                // Still converging on the same state: draw it again a refresh (or the cap, if longer) later, unless a
                // new state comes first. Mailbox presentation never blocks, so without this the same image redraws
                // thousands of times a second.
                else if (v.wantsMore && !retry)
                {
                    v.converging = true;
                    v.convergeAt = std::chrono::steady_clock::now() +
                                   std::max(std::chrono::duration_cast<std::chrono::steady_clock::duration>(refreshPeriod(v)), frameInterval(v));
                }
            }
        }

        for (auto& t : tasks)
            t->done.set_exception(std::make_exception_ptr(std::runtime_error("the renderer stopped")));
        tasks.clear();
        for (auto& [id, v] : viewports)
            destroyViewport(*v);
        viewports.clear();
        destroySpareCommands();
        // The worker takes the mutex when it finishes.
        lock.unlock();
        if (envWorker.joinable())
            envWorker.join();
        lock.lock();
        vkDeviceWaitIdle(vk.device);
        destroyMeshes();
        removed.notify_all();
    }
};

Renderer::Renderer() : m(std::make_unique<Impl>()) {}
Renderer::~Renderer() { stop(); }

Renderer& Renderer::get()
{
    static Renderer r;
    return r;
}

bool Renderer::start()
{
    if (m->started)
        return true;
#ifdef NDEBUG
    bool validation = std::getenv("LILA_VK_VALIDATION") != nullptr;
#else
    bool validation = true;
#endif
    if (!m->vk.init(validation))
        return false;
    if (m->vk.properties.limits.maxPushConstantsSize < 256)
        log::warn("render: GPU push constant limit is {} bytes, so the grid may not draw", m->vk.properties.limits.maxPushConstantsSize);
    {
        driverGuard::Scope guard(kViewportGuard, !m->vk.basic);
        m->initDescriptors();
    }
    gpuProfile::start(m->vk);
    m->quit = false;
    m->started = true;
    m->thread = std::thread([this] { m->loop(); });
    return true;
}

void Renderer::stop()
{
    if (!m->started)
        return;
    {
        std::scoped_lock lock(m->mutex);
        m->quit = true;
    }
    m->cv.notify_all();
    m->thread.join();
    std::unique_lock deviceUse(compute::offThreadDeviceUse());
    for (const auto& hook : m->stopHooks)
        hook(m->vk);
    gpuProfile::stop();
    compute::finishDestroys();
    compute::sharedPipelines().clear(m->vk);
    GpuImage::releaseAll(m->vk);
    m->destroyPipelines();
    m->destroyDescriptors();
    m->vk.shutdown();
    m->started = false;
}

void Renderer::addStopHook(std::function<void(VulkanContext& vk)> fn)
{
    m->stopHooks.push_back(std::move(fn));
}

bool Renderer::running() const { return m->started; }
bool Renderer::deviceLost() const { return m->deviceLost; }

bool Renderer::framePending(ViewportId id) const
{
    std::scoped_lock lock(m->mutex);
    auto it = m->viewports.find(id);
    return it != m->viewports.end() && it->second->pending;
}

void Renderer::redraw()
{
    {
        std::scoped_lock lock(m->mutex);
        for (auto& [id, v] : m->viewports)
            if (v->hasState)
            {
                // Counted as a new frame, so temporal accumulation doesn't average the old image in.
                ++v->submitted;
                v->pending = true;
            }
    }
    m->cv.notify_all();
}

ViewportId Renderer::addViewport(uintptr_t nativeWindow, int width, int height)
{
    std::scoped_lock lock(m->mutex);
    auto v = std::make_unique<Viewport>();
    v->window = nativeWindow;
    v->width = width;
    v->height = height;
    ViewportId id = m->nextId++;
    m->viewports[id] = std::move(v);
    return id;
}

void Renderer::removeViewport(ViewportId id)
{
    if (!m->started)
        return;
    std::unique_lock lock(m->mutex);
    m->toRemove.push_back(id);
    m->cv.notify_all();
    m->removed.wait(lock, [&] { return !m->viewports.contains(id) || m->quit; });
}

void Renderer::removeAllViewports()
{
    if (!m->started)
        return;
    std::unique_lock lock(m->mutex);
    for (auto& [id, v] : m->viewports)
        m->toRemove.push_back(id);
    m->cv.notify_all();
    m->removed.wait(lock, [&] { return m->viewports.empty() || m->quit; });
}

void Renderer::resize(ViewportId id, int width, int height)
{
    {
        std::scoped_lock lock(m->mutex);
        auto it = m->viewports.find(id);
        if (it == m->viewports.end())
            return;
        Viewport& v = *it->second;
        if (v.width == width && v.height == height)
            return;
        // The swapchain is rebuilt with the next submitted frame, which carries the matching projection.
        v.width = width;
        v.height = height;
        v.needsRecreate = true;
    }
}

void Renderer::submit(ViewportId id, FrameState state)
{
    LILA_ZONE();
    auto next = std::make_shared<FrameState>(std::move(state));
    std::vector<std::shared_ptr<FrameState>> done;
    {
        std::scoped_lock lock(m->mutex);
        LILA_ZONE_N("renderer.submit locked");
        auto it = m->viewports.find(id);
        if (it == m->viewports.end())
            return;
        Viewport& v = *it->second;
        std::shared_ptr<FrameState> previous = std::exchange(v.state, std::move(next));
        done.swap(v.retired);
        // The render thread may still be drawing the replaced frame; it hands it back through retired once it lets go.
        if (previous && previous != v.drawing)
            done.push_back(std::move(previous));
        for (std::shared_ptr<FrameState>& f : done)
        {
            render::reuseBuffers(v.spare, *f);
            // Draws the new frame shares cost nothing to let go; a list of its own can hold a replaced scene's last references.
            if (f->meshes.sameList(v.state->meshes))
                f->meshes.clear();
        }
        ++v.submitted;
        v.pending = true;
        v.hasState = true;
        v.retries = 0;
    }
    m->cv.notify_all();
    // The frames before can hold the last references to a replaced scene's draws: gigabytes, freed off the main thread.
    for (std::shared_ptr<FrameState>& f : done)
        if (constexpr size_t kOnItsOwn = 1000; f->meshes.size() >= kOnItsOwn)
            release::later(std::move(f));
}

void Renderer::reuseBuffers(ViewportId id, FrameState& state)
{
    std::scoped_lock lock(m->mutex);
    if (auto it = m->viewports.find(id); it != m->viewports.end())
        render::reuseBuffers(state, it->second->spare);
}

Renderer::FrameStats Renderer::stats(ViewportId id) const
{
    std::scoped_lock lock(m->mutex);
    auto it = m->viewports.find(id);
    return it == m->viewports.end() ? FrameStats{} : it->second->stats;
}

bool Renderer::renderOffscreenFrames(std::vector<FrameState> frames, int width, int height, int samples, bool hdr, OffscreenResult& out,
                                     std::string* err)
{
    if (frames.empty())
    {
        if (err)
            *err = "no frames";
        return false;
    }
    if (!m->started)
    {
        if (err)
            *err = "renderer not running";
        return false;
    }
    if (width < 1 || height < 1 || width > 16384 || height > 16384)
    {
        if (err)
            *err = "size out of range";
        return false;
    }
    auto job = std::make_shared<OffscreenJob>();
    job->frames = std::move(frames);
    job->width = width;
    job->height = height;
    job->samples = std::clamp(samples, 1, 4096);
    job->hdr = hdr;
    const size_t draws = job->frames.size() * size_t(job->samples);
    std::unique_lock lock(m->mutex);
    m->offscreenJobs.push_back(job);
    m->cv.notify_all();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60) + std::chrono::milliseconds(250) * draws;
    // In slices: after a lost device the render thread can stay in the driver and never signal.
    while (!m->offscreenDone.wait_for(lock, std::chrono::milliseconds(500), [&] { return job->done || m->quit; }) && !m->deviceLost &&
           std::chrono::steady_clock::now() < until)
    {
    }
    if (!job->done || m->deviceLost)
    {
        std::erase(m->offscreenJobs, job);
        if (err)
            *err = m->deviceLost ? "the graphics driver stopped responding. Save your scene and restart Lila to render again"
                                 : "timed out waiting for the render thread";
        return false;
    }
    if (!job->ok)
    {
        if (err)
            *err = job->error;
        return false;
    }
    out.bgra = std::move(job->pixels);
    out.hdr = std::move(job->hdrPixels);
    out.depth = std::move(job->depthPixels);
    out.timing = job->timing;
    return true;
}

bool Renderer::renderOffscreen(FrameState state, int width, int height, std::vector<uint8_t>& bgra, std::string* err, FrameStats* timing,
                               int repeat, int samples)
{
    auto fail = [&](const std::string& e) {
        if (err)
            *err = e;
        return false;
    };
    if (!m->started)
        return fail("renderer not running");
    if (width < 1 || height < 1 || width > 8192 || height > 8192)
        return fail("size out of range");
    auto job = std::make_shared<OffscreenJob>();
    job->state = std::move(state);
    job->width = width;
    job->height = height;
    job->repeat = std::clamp(repeat, 1, 1000);
    job->samples = std::clamp(samples, 1, 4096);
    std::unique_lock lock(m->mutex);
    m->offscreenJobs.push_back(job);
    m->cv.notify_all();
    const auto limit = std::chrono::seconds(60) + std::chrono::milliseconds(250) * job->samples;
    if (!m->offscreenDone.wait_for(lock, limit, [&] { return job->done || m->quit; }) || !job->done)
    {
        std::erase(m->offscreenJobs, job);
        return fail("timed out waiting for the render thread");
    }
    if (!job->ok)
        return fail(job->error);
    bgra = std::move(job->pixels);
    if (timing)
        *timing = job->timing;
    return true;
}

std::string Renderer::deviceName() const
{
    return m->vk.deviceName;
}

Renderer::GpuInfo Renderer::gpuInfo() const
{
    GpuInfo info;
    if (!running())
        return info;
    info.name = m->vk.deviceName;
    info.discrete = m->vk.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    info.rayTracing = m->vk.rayQuery;
    info.basic = m->vk.basic;
    info.basicFromCrash = m->vk.basicFromCrash;
    info.bindless = m->bindless;
    info.vendorId = m->vk.properties.vendorID;
    info.deviceId = m->vk.properties.deviceID;
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(m->vk.physical, &mem);
    for (uint32_t i = 0; i < mem.memoryHeapCount; ++i)
        if (mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            info.vramBytes += mem.memoryHeaps[i].size;
    return info;
}

std::future<void> Renderer::runTask(GpuTask task)
{
    auto t = std::make_unique<Impl::QueuedTask>();
    t->step = std::move(task);
    std::future<void> f = t->done.get_future();
    std::scoped_lock lock(m->mutex);
    if (!m->started || m->quit)
    {
        t->done.set_exception(std::make_exception_ptr(std::runtime_error("the renderer is not running")));
        return f;
    }
    m->tasks.push_back(std::move(t));
    m->cv.notify_all();
    return f;
}

VulkanContext* Renderer::context()
{
    return m->started ? &m->vk : nullptr;
}

std::shared_ptr<const EnvProbe> Renderer::environmentProbe(const std::string& path) const
{
    std::scoped_lock lock(m->probeMutex);
    return m->probePath == path ? m->probe : nullptr;
}
} // namespace lila::render
