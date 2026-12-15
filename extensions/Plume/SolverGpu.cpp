// The gas solver on the GPU through lila::gpu: shaders/plume_solver.slang holds the kernels, this file drives one step.
// The buffers keep the state between steps; frames are read back for the cache.

#include "Plume.h"
#include "Program.h"

#include <lila/GpuCompute.h>
#include <lila/Log.h>
#include <lila/Profile.h>

#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <stdexcept>

using namespace lila;

namespace plume
{
namespace
{
enum Buf
{
    BDensity,
    BTemperature,
    BFuel,
    BFlame,
    BU,
    BV,
    BW,
    BSolid,
    BAccel,
    BCurl,
    BCurlLen,
    BExpansion,
    BEmitters,
    BColliders,
    BForces,
    BCellVel,
    BScene,
    BBlob, // sdf values and points of the sources
    BHat,
    BLo,
    BHi,
    BNewU,
    BNewV,
    BNewW,
    BRows, // sums on the way to a field's total
    BSlices,
    BTotalBefore,
    BTotalAfter,
    BCustom0,
    BCustom1,
    BCustom2,
    BCustom3,
    BGraphIn,
    BGraphOut,
    BGraphU,
    BPhi0,  // then per level: phi, f, r, solid
};

constexpr int kMaxLevels = 10;
int phiId(int l) { return BPhi0 + l * 4; }
int fId(int l) { return BPhi0 + l * 4 + 1; }
int rId(int l) { return BPhi0 + l * 4 + 2; }
int solidId(int l) { return l == 0 ? BSolid : BPhi0 + l * 4 + 3; }

enum Kernel
{
    KMarkSolids,
    KEmit,
    KEmitVelocity,
    KAdvectHat,
    KAdvectCorrect,
    KClampCopy,
    KBurn,
    KCurl,
    KAccel,
    KFaceAccel,
    KWallFaces,
    KDivergence,
    KSmooth,
    KResidual,
    KRestrict,
    KRestrictSolid,
    KProlong,
    KGradient,
    KDissipate,
    KCellVelocity,
    KSumRows,
    KCapTotal,
    KPackGraph,
    KUnpackGraph,
    KernelCount,
};
constexpr const char* kEntries[KernelCount] = {"markSolidsCS", "emitCS", "emitVelocityCS", "advectHatCS", "advectCorrectCS", "clampCopyCS",
                                               "burnCS", "curlCS", "accelCS", "faceAccelCS", "wallFacesCS", "divergenceCS", "smoothCS",
                                               "residualCS", "restrictCS", "restrictSolidCS", "prolongCS", "gradientCS", "dissipateCS", "cellVelocityCS",
                                               "sumRowsCS", "capTotalCS", "packGraphCS", "unpackGraphCS"};

struct EmitterG
{
    glm::vec4 rows[3], sdfRows[3];
    glm::vec4 shape, size, values, velocity, centre, noise;
    glm::ivec4 sdfDims;
    glm::uvec4 seed;
    uint64_t sdf = 0, points = 0;
};
static_assert(sizeof(EmitterG) == 240);
struct ColliderG
{
    glm::vec4 rows[3], sdfRows[3];
    glm::vec4 shape, size;
    glm::ivec4 sdfDims;
    uint64_t sdf = 0, points = 0;
};
static_assert(sizeof(ColliderG) == 160);
struct ForceG
{
    glm::vec4 centre, axis, params;
    glm::uvec4 seed;
};
static_assert(sizeof(ForceG) == 64);
struct SceneG
{
    uint64_t density, temperature, fuel, flame, u, v, w, solid, accel, curl, curlLen, expansion, emitters, colliders, forces, cellVel;
    uint64_t custom[4];
    glm::ivec4 dims;
    glm::vec4 origin, up, wind, p0, p1, p2, p3, decay, decay2;
    glm::uvec4 counts, seed;
    glm::vec4 colliderVel;
};
static_assert(sizeof(SceneG) == 160 + 13 * 16);
struct Push
{
    uint64_t scene = 0, a = 0, b = 0, c = 0, d = 0, pad0 = 0;
    glm::ivec4 n{0}, lo{0};
    glm::vec4 f{0.0f};
    glm::uvec4 k{0};
};
static_assert(sizeof(Push) == 112);

void rowsOf(const glm::dmat4& m, glm::vec4 out[3])
{
    for (int i = 0; i < 3; ++i)
        out[i] = glm::vec4(glm::dvec4(m[0][i], m[1][i], m[2][i], m[3][i]));
}

class GpuBackend final : public Backend
{
public:
    const char* name() const override { return "GPU"; }

    void reset(const Params& p) override
    {
        mDims = p.dims;
        mSeconds = 0.0;
        mLevels.clear();
        glm::ivec3 n = mDims;
        while (mLevels.size() < size_t(kMaxLevels))
        {
            mLevels.push_back(n);
            if (!canCoarsen(n))
                break;
            n /= 2;
        }
        std::string err;
        const bool ok = mSession.run(
            [&](gpu::Recorder& r) {
                for (int b = BDensity; b <= BFlame; ++b)
                {
                    r.buffer(b, cells() * 4);
                    r.fill(b, 0);
                }
                size_t un = size_t(mDims.x + 1) * mDims.y * mDims.z, vn = size_t(mDims.x) * (mDims.y + 1) * mDims.z,
                       wn = size_t(mDims.x) * mDims.y * (mDims.z + 1);
                const std::array<std::pair<int, size_t>, 7> vel = {{{BU, un}, {BV, vn}, {BW, wn}, {BNewU, un}, {BNewV, vn}, {BNewW, wn}, {BHat, std::max({un, vn, wn})}}};
                for (auto [id, count] : vel)
                {
                    r.buffer(id, count * 4);
                    r.fill(id, 0);
                }
                for (int b : {BLo, BHi})
                    r.buffer(b, std::max({un, vn, wn}) * 4);
                r.buffer(BRows, size_t(mDims.y) * mDims.z * 4);
                r.buffer(BSlices, size_t(mDims.z) * 4);
                r.buffer(BTotalBefore, 16);
                r.buffer(BTotalAfter, 16);
                r.buffer(BSolid, cells() * 4);
                r.fill(BSolid, 0);
                for (int b : {BAccel, BCurl})
                    r.buffer(b, cells() * 12);
                for (int b : {BCustom0, BCustom1, BCustom2, BCustom3})
                {
                    // Grids no graph uses still need an address.
                    r.buffer(b, cells() * 4);
                    r.fill(b, 0);
                }
                for (int b : {BCurlLen, BExpansion, BCellVel})
                    r.buffer(b, b == BCellVel ? cells() * 12 : cells() * 4);
                for (size_t l = 0; l < mLevels.size(); ++l)
                {
                    const size_t count = size_t(mLevels[l].x) * mLevels[l].y * mLevels[l].z;
                    r.buffer(phiId(int(l)), count * 4);
                    r.fill(phiId(int(l)), 0);
                    r.buffer(fId(int(l)), count * 4);
                    r.buffer(rId(int(l)), count * 4);
                    if (l > 0)
                        r.buffer(solidId(int(l)), count * 4);
                }
                r.barrier();
            },
            &err);
        if (!ok)
            throw std::runtime_error("plume GPU: " + err);
    }

    void step(const Params& p, const Inputs& in, double dt) override
    {
        LILA_ZONE_N("Plume GPU step");
        if (p.dims != mDims)
            reset(p);
        mVoxel = float(p.voxel);
        std::vector<EmitterG> emitters;
        std::vector<ColliderG> colliders;
        std::vector<ForceG> forces;
        std::vector<float> blob;
        struct Boxed
        {
            glm::ivec3 lo, n;
            bool velocity;
        };
        std::vector<Boxed> boxes;
        auto addRegion = [&](const Region& r, glm::vec4 rows[3], glm::vec4 sdfRows[3], glm::vec4& shape, glm::ivec4& sdfDims, size_t& sdfAt, size_t& pointsAt) {
            rowsOf(r.toShape, rows);
            rowsOf(r.sdf ? r.sdf->worldToIndex : glm::dmat4(1.0), sdfRows);
            shape = {float(int(r.shape)), float(r.radius), float(r.height), float(r.scale)};
            sdfDims = glm::ivec4(r.sdf ? r.sdf->dims : glm::ivec3(0), int(r.points.size()));
            sdfAt = pointsAt = SIZE_MAX;
            if (r.sdf && !r.sdf->values.empty())
            {
                sdfAt = blob.size();
                blob.insert(blob.end(), r.sdf->values.begin(), r.sdf->values.end());
            }
            if (!r.points.empty())
            {
                pointsAt = blob.size();
                for (const glm::dvec3& q : r.points)
                    for (int c = 0; c < 3; ++c)
                        blob.push_back(float(q[c]));
            }
        };
        std::vector<std::array<size_t, 2>> emitterBlob, colliderBlob;
        for (const Emitter& e : in.emitters)
        {
            glm::ivec3 lo, hi;
            if (e.strength <= 0.0 || !regionVoxels(e.region, p, lo, hi))
                continue;
            EmitterG g{};
            size_t sdfAt, pointsAt;
            addRegion(e.region, g.rows, g.sdfRows, g.shape, g.sdfDims, sdfAt, pointsAt);
            emitterBlob.push_back({sdfAt, pointsAt});
            g.size = glm::vec4(glm::vec3(e.region.size), e.add ? 1.0f : 0.0f);
            g.values = {float(e.smoke), float(e.fuel), float(e.temperature), float(e.strength)};
            g.velocity = glm::vec4(glm::vec3(e.velocity), float(e.normalSpeed));
            const glm::dvec3 centre = e.region.shape == Shape::Points ? glm::dvec3(0.0) : glm::dvec3(glm::inverse(e.region.toShape) * glm::dvec4(0, 0, 0, 1));
            const bool moves = glm::length(e.velocity) > 0.0 || e.normalSpeed != 0.0;
            g.centre = glm::vec4(glm::vec3(centre), moves ? 1.0f : 0.0f);
            g.noise = {float(e.noise), float(e.noiseScale), float(mSeconds * e.noiseSpeed), 0.0f};
            g.seed = {uint32_t(e.seed), uint32_t(e.seed >> 32), 0u, 0u};
            emitters.push_back(g);
            boxes.push_back({lo, hi - lo + 1, moves});
        }
        for (const Collider& c : in.colliders)
        {
            ColliderG g{};
            size_t sdfAt, pointsAt;
            addRegion(c.region, g.rows, g.sdfRows, g.shape, g.sdfDims, sdfAt, pointsAt);
            colliderBlob.push_back({sdfAt, pointsAt});
            g.size = glm::vec4(glm::vec3(c.region.size), 0.0f);
            colliders.push_back(g);
        }
        for (const Force& f : in.forces)
            forces.push_back({{glm::vec3(f.centre), float(int(f.kind))},
                              {glm::vec3(f.axis), float(f.strength)},
                              {float(f.radius), float(f.falloff), float(f.scale), 0.0f},
                              {uint32_t(f.seed), uint32_t(f.seed >> 32), 0u, 0u}});

        SceneG s{};
        const glm::dvec3 up = glm::normalize(p.up);
        s.dims = glm::ivec4(p.dims, 0);
        s.origin = glm::vec4(glm::vec3(p.origin), float(p.voxel));
        s.up = glm::vec4(glm::vec3(up), float(dt));
        s.wind = glm::vec4(glm::vec3(p.wind), float(1.0 - std::exp(-p.windInfluence * dt)));
        s.p0 = {float(p.buoyancy), float(p.smokeWeight), float(p.vorticity * p.voxel * 4.0), float(p.turbulence)};
        s.p1 = {float(p.turbulenceScale), float(mSeconds * p.turbulenceSpeed), float(mSeconds), float(p.ignition)};
        s.p2 = {float(std::exp(-p.burnRate * dt)), float(p.burnHeat), float(p.burnSmoke), float(p.expansion)};
        s.p3 = {float(p.flameGain), float(1.0 / std::max(dt, 1e-9)), 0.0f, 0.0f};
        s.decay = {float(std::exp(-p.smokeDissipation * dt)), float(std::exp(-p.cooling * dt)), float(std::exp(-p.flameDecay * dt)),
                   float(std::exp(-p.fuelDissipation * dt))};
        s.decay2 = {float(std::exp(-p.velocityDamping * dt)), p.closedFloor ? 1.0f : 0.0f, p.closedSides ? 1.0f : 0.0f, 0.0f};
        s.counts = {uint32_t(emitters.size()), uint32_t(colliders.size()), uint32_t(forces.size()), 0u};
        s.seed = {uint32_t(p.seed), uint32_t(p.seed >> 32), 0u, 0u};
        s.colliderVel = in.colliders.empty() ? glm::vec4(0.0f) : glm::vec4(glm::vec3(in.colliders.front().velocity), 0.0f);
        const bool mac = p.advection == Advection::MacCormack;
        const bool vorticity = p.vorticity > 0.0;

        // Compiled before the run, so a graph that doesn't compile fails here with its message.
        std::array<std::string, kStageCount> graphFiles;
        std::array<int, kStageCount> graphKernels{};
        std::vector<glm::vec4> graphU;
        if (in.program && in.values)
        {
            graphU = uniformsOf(*in.values, p, mSeconds, dt);
            for (int st = 0; st < kStageCount; ++st)
                if (const StageCode& code = in.program->stages[size_t(st)]; !code.source.empty())
                {
                    graphFiles[size_t(st)] = stageSpirvFile(code);
                    graphKernels[size_t(st)] = mGraphKernels.try_emplace(code.hash, KernelCount + int(mGraphKernels.size())).first->second;
                }
        }

        std::string err;
        const bool ok = mSession.run(
            [&](gpu::Recorder& r) {
                for (int k = 0; k < KernelCount; ++k)
                    r.kernel(k, "plume_solver.spv", kEntries[k], sizeof(Push));
                for (int c = 0; c < 4; ++c)
                    s.custom[c] = r.address(BCustom0 + c);
                s.density = r.address(BDensity);
                s.temperature = r.address(BTemperature);
                s.fuel = r.address(BFuel);
                s.flame = r.address(BFlame);
                s.u = r.address(BU);
                s.v = r.address(BV);
                s.w = r.address(BW);
                s.solid = r.address(BSolid);
                s.accel = r.address(BAccel);
                s.curl = r.address(BCurl);
                s.curlLen = r.address(BCurlLen);
                s.expansion = r.address(BExpansion);
                s.cellVel = r.address(BCellVel);
                const uint64_t blobAddress = r.buffer(BBlob, std::max<size_t>(blob.size() * 4, 16));
                auto bind = [&](auto& list, const std::vector<std::array<size_t, 2>>& at) {
                    for (size_t i = 0; i < list.size(); ++i)
                    {
                        list[i].sdf = at[i][0] == SIZE_MAX ? 0 : blobAddress + at[i][0] * 4;
                        list[i].points = at[i][1] == SIZE_MAX ? 0 : blobAddress + at[i][1] * 4;
                    }
                };
                bind(emitters, emitterBlob);
                bind(colliders, colliderBlob);
                s.emitters = r.buffer(BEmitters, std::max<size_t>(emitters.size(), 1) * sizeof(EmitterG));
                s.colliders = r.buffer(BColliders, std::max<size_t>(colliders.size(), 1) * sizeof(ColliderG));
                s.forces = r.buffer(BForces, std::max<size_t>(forces.size(), 1) * sizeof(ForceG));
                r.buffer(BScene, sizeof(SceneG));
                r.upload(BScene, &s, sizeof s);
                if (!emitters.empty())
                    r.upload(BEmitters, emitters.data(), emitters.size() * sizeof(EmitterG));
                if (!colliders.empty())
                    r.upload(BColliders, colliders.data(), colliders.size() * sizeof(ColliderG));
                if (!forces.empty())
                    r.upload(BForces, forces.data(), forces.size() * sizeof(ForceG));
                if (!blob.empty())
                    r.upload(BBlob, blob.data(), blob.size() * 4);
                if (!graphU.empty())
                {
                    const auto& field = in.values->meshField;
                    r.buffer(BGraphIn, cells() * (field ? 64 : 48));
                    if (field)
                        r.upload(BGraphIn, field->data(), field->size() * sizeof(glm::vec4), cells() * 48);
                    r.buffer(BGraphOut, cells() * 48);
                    r.buffer(BGraphU, graphU.size() * sizeof(glm::vec4));
                    r.upload(BGraphU, graphU.data(), graphU.size() * sizeof(glm::vec4));
                }
                r.barrier();
                const uint64_t scene = r.address(BScene);

                const glm::ivec3 d = mDims;
                auto go = [&](int kernel, const glm::ivec3& n, Push& push) {
                    push.scene = scene;
                    r.dispatch(kernel, &push, uint32_t(n.x + 3) / 4, uint32_t(n.y + 3) / 4, uint32_t(n.z + 3) / 4);
                    r.barrier();
                };

                const auto graph = [&](Stage stage) {
                    const std::string& file = graphFiles[size_t(stage)];
                    if (file.empty())
                        return;
                    const gpu::Slot slots[] = {{0, gpu::SlotKind::Uniform}, {1}, {2}, {3}};
                    const int kernel = graphKernels[size_t(stage)];
                    r.boundKernel(kernel, file.c_str(), "texMain", slots);
                    Push pack;
                    pack.a = r.address(BGraphIn);
                    go(KPackGraph, d, pack);
                    const gpu::Bind binds[] = {{1, BGraphU}, {2, BGraphIn}, {3, BGraphOut}};
                    const uint32_t groups = uint32_t((cells() + 63) / 64);
                    r.dispatchBound(kernel, binds, std::min(groups, 65535u), (groups + 65534) / 65535);
                    r.barrier();
                    Push unpack;
                    unpack.a = r.address(BGraphOut);
                    go(KUnpackGraph, d, unpack);
                    if (!in.program->stages[size_t(stage)].writesVelocity)
                        return;
                    for (int axis = 0; axis < 3; ++axis)
                    {
                        Push push;
                        push.k = {uint32_t(axis), 1u, 0u, 0u};
                        glm::ivec3 n = d;
                        n[axis] += 1;
                        go(KFaceAccel, n, push);
                    }
                };

                {
                    Push push;
                    go(KMarkSolids, d, push);
                }
                graph(Stage::Solids);
                for (size_t i = 0; i < emitters.size(); ++i)
                {
                    Push push;
                    push.n = glm::ivec4(boxes[i].n, 0);
                    push.lo = glm::ivec4(boxes[i].lo, 0);
                    push.k.x = uint32_t(i);
                    go(KEmit, boxes[i].n, push);
                    if (boxes[i].velocity)
                    {
                        Push pv = push;
                        go(KEmitVelocity, boxes[i].n, pv);
                    }
                }
                graph(Stage::Emit);
                // Advect: every field reads the velocity of the step's start, so results go to side buffers first.
                auto advect = [&](int src, const glm::ivec3& n, const glm::vec3& offset, bool scalar, int out) {
                    Push push;
                    push.a = r.address(src);
                    push.b = r.address(BHat);
                    push.c = r.address(BLo);
                    push.d = r.address(BHi);
                    push.n = glm::ivec4(n, 0);
                    push.f = glm::vec4(offset, 0.0f);
                    push.k = {scalar ? 1u : 0u, scalar ? 1u : 0u, mac && scalar ? 1u : 0u, 0u};
                    go(KAdvectHat, n, push);
                    int result = BHat;
                    if (mac && scalar)
                    {
                        Push pc = push;
                        pc.k = {scalar ? 1u : 0u, 0u, 1u, 0u};
                        go(KAdvectCorrect, n, pc);
                        result = BLo;
                    }
                    // Straight copies go through a kernel so scalars can be floored at 0.
                    Push pcopy;
                    pcopy.a = r.address(result);
                    pcopy.b = r.address(out);
                    const size_t count = size_t(n.x) * n.y * n.z;
                    pcopy.n = glm::ivec4(int(count), 0, 0, 0);
                    pcopy.k.x = scalar ? 1u : 0u;
                    pcopy.scene = scene;
                    r.dispatch(KClampCopy, &pcopy, uint32_t((count + 63) / 64) > 65535 ? 65535 : uint32_t((count + 63) / 64),
                               uint32_t((count + 63) / 64 + 65534) / 65535);
                    r.barrier();
                };
                // Scalars first: they trace through u, v, w, which the velocity pass leaves in place until copied below.
                advect(BU, d + glm::ivec3(1, 0, 0), glm::vec3(0.0f, 0.5f, 0.5f), false, BNewU);
                advect(BV, d + glm::ivec3(0, 1, 0), glm::vec3(0.5f, 0.0f, 0.5f), false, BNewV);
                advect(BW, d + glm::ivec3(0, 0, 1), glm::vec3(0.5f, 0.5f, 0.0f), false, BNewW);
                auto total = [&](int field, int out) {
                    const std::array<std::pair<glm::ivec3, std::pair<int, int>>, 3> passes = {
                        {{d, {field, BRows}}, {{d.y, d.z, 1}, {BRows, BSlices}}, {{d.z, 1, 1}, {BSlices, out}}}};
                    for (const auto& [n, io] : passes)
                    {
                        Push push;
                        push.scene = scene;
                        push.a = r.address(io.first);
                        push.b = r.address(io.second);
                        push.n = glm::ivec4(n, 0);
                        r.dispatch(KSumRows, &push, uint32_t(n.y + 7) / 8, uint32_t(n.z + 7) / 8);
                        r.barrier();
                    }
                };
                std::vector<int> scalars = {BDensity, BTemperature, BFuel, BFlame};
                for (int c = 0; c < 4; ++c)
                    if (in.carried[size_t(c)])
                        scalars.push_back(BCustom0 + c);
                for (int b : scalars)
                {
                    total(b, BTotalBefore);
                    advect(b, d, glm::vec3(0.5f), true, b);
                    total(b, BTotalAfter);
                    Push push;
                    push.a = r.address(b);
                    push.b = r.address(BTotalBefore);
                    push.c = r.address(BTotalAfter);
                    push.n = glm::ivec4(d, 0);
                    go(KCapTotal, d, push);
                }
                r.copy(BNewU, BU, size_t(d.x + 1) * d.y * d.z * 4);
                r.copy(BNewV, BV, size_t(d.x) * (d.y + 1) * d.z * 4);
                r.copy(BNewW, BW, size_t(d.x) * d.y * (d.z + 1) * 4);
                r.barrier();

                graph(Stage::Advect);
                {
                    Push push;
                    go(KBurn, d, push);
                }
                graph(Stage::Burn);
                if (vorticity)
                {
                    Push push;
                    go(KCurl, d, push);
                }
                {
                    Push push;
                    push.k.x = vorticity ? 1u : 0u;
                    go(KAccel, d, push);
                }
                for (int axis = 0; axis < 3; ++axis)
                {
                    Push push;
                    push.k.x = uint32_t(axis);
                    glm::ivec3 n = d;
                    n[axis] += 1;
                    go(KFaceAccel, n, push);
                }
                graph(Stage::Forces);
                for (int axis = 0; axis < 3; ++axis)
                {
                    Push push;
                    push.k.x = uint32_t(axis);
                    glm::ivec3 n = d;
                    n[axis] += 1;
                    go(KWallFaces, n, push);
                }
                {
                    Push push;
                    push.a = r.address(fId(0));
                    go(KDivergence, d, push);
                }
                project(r, scene, p.pressureCycles);
                for (int axis = 0; axis < 3; ++axis)
                {
                    Push push;
                    push.a = r.address(phiId(0));
                    push.k.x = uint32_t(axis);
                    glm::ivec3 n = d;
                    n[axis] += 1;
                    go(KGradient, n, push);
                }
                {
                    Push push;
                    go(KDissipate, d + 1, push);
                }
                graph(Stage::Dissipate);
            },
            &err);
        if (!ok)
            throw std::runtime_error("plume GPU: " + (err.empty() ? "the step failed" : err));
        mSeconds += dt;
    }

    void read(std::vector<float>& density, std::vector<float>& temperature, std::vector<float>& flame, std::vector<glm::vec3>& velocity) override
    {
        std::string err;
        const size_t bytes = cells() * 4;
        const bool ok = mSession.run(
            [&](gpu::Recorder& r) {
                for (int k = 0; k < KernelCount; ++k)
                    r.kernel(k, "plume_solver.spv", kEntries[k], sizeof(Push));
                Push push;
                push.scene = r.address(BScene);
                r.dispatch(KCellVelocity, &push, uint32_t(mDims.x + 3) / 4, uint32_t(mDims.y + 3) / 4, uint32_t(mDims.z + 3) / 4);
                r.barrier();
                r.readback(BDensity, bytes);
                r.readback(BTemperature, bytes);
                r.readback(BFlame, bytes);
                r.readback(BCellVel, cells() * 12);
            },
            &err);
        if (!ok)
            throw std::runtime_error("plume GPU: " + err);
        density.resize(cells());
        temperature.resize(cells());
        flame.resize(cells());
        velocity.resize(cells());
        mSession.read(BDensity, density.data(), bytes);
        mSession.read(BTemperature, temperature.data(), bytes);
        mSession.read(BFlame, flame.data(), bytes);
        mSession.read(BCellVel, velocity.data(), cells() * 12);
    }

    double seconds() const override { return mSeconds; }

private:
    size_t cells() const { return size_t(mDims.x) * mDims.y * mDims.z; }

    void smooth(gpu::Recorder& r, uint64_t scene, int l, int sweeps)
    {
        for (int s = 0; s < sweeps; ++s)
            for (uint32_t colour = 0; colour < 2; ++colour)
            {
                Push push;
                push.scene = scene;
                push.a = r.address(phiId(l));
                push.b = r.address(fId(l));
                push.d = r.address(solidId(l));
                push.n = glm::ivec4(mLevels[size_t(l)], 0);
                push.f.x = mSpacing[size_t(l)];
                push.k.x = colour;
                const glm::ivec3& n = mLevels[size_t(l)];
                r.dispatch(KSmooth, &push, uint32_t(n.x + 3) / 4, uint32_t(n.y + 3) / 4, uint32_t(n.z + 3) / 4);
                r.barrier();
            }
    }

    void vcycle(gpu::Recorder& r, uint64_t scene, int l)
    {
        const int last = int(mLevels.size()) - 1;
        if (l == last)
        {
            smooth(r, scene, l, coarsestSweeps(mLevels[size_t(l)]));
            return;
        }
        smooth(r, scene, l, 3);
        {
            Push push;
            push.scene = scene;
            push.a = r.address(phiId(l));
            push.b = r.address(fId(l));
            push.c = r.address(rId(l));
            push.d = r.address(solidId(l));
            push.n = glm::ivec4(mLevels[size_t(l)], 0);
            push.f.x = mSpacing[size_t(l)];
            const glm::ivec3& n = mLevels[size_t(l)];
            r.dispatch(KResidual, &push, uint32_t(n.x + 3) / 4, uint32_t(n.y + 3) / 4, uint32_t(n.z + 3) / 4);
            r.barrier();
        }
        {
            Push push;
            push.scene = scene;
            push.a = r.address(rId(l));
            push.b = r.address(solidId(l));
            push.c = r.address(fId(l + 1));
            push.d = r.address(phiId(l + 1));
            push.n = glm::ivec4(mLevels[size_t(l + 1)], 0);
            push.lo = glm::ivec4(mLevels[size_t(l)], 0);
            const glm::ivec3& n = mLevels[size_t(l + 1)];
            r.dispatch(KRestrict, &push, uint32_t(n.x + 3) / 4, uint32_t(n.y + 3) / 4, uint32_t(n.z + 3) / 4);
            r.barrier();
        }
        vcycle(r, scene, l + 1);
        {
            Push push;
            push.scene = scene;
            push.a = r.address(phiId(l));
            push.b = r.address(solidId(l));
            push.c = r.address(phiId(l + 1));
            push.d = r.address(solidId(l + 1));
            push.n = glm::ivec4(mLevels[size_t(l)], 0);
            push.lo = glm::ivec4(mLevels[size_t(l + 1)], 0);
            const glm::ivec3& n = mLevels[size_t(l)];
            r.dispatch(KProlong, &push, uint32_t(n.x + 3) / 4, uint32_t(n.y + 3) / 4, uint32_t(n.z + 3) / 4);
            r.barrier();
        }
        smooth(r, scene, l, 3);
    }

    void project(gpu::Recorder& r, uint64_t scene, int cycles)
    {
        mSpacing.assign(mLevels.size(), 0.0f);
        // The voxel of level 0 sits in the scene; coarser levels double it. Their solids follow from the finer ones.
        mSpacing[0] = mVoxel;
        for (size_t l = 1; l < mLevels.size(); ++l)
        {
            mSpacing[l] = mSpacing[l - 1] * 2.0f;
            Push push;
            push.scene = scene;
            push.a = r.address(solidId(int(l - 1)));
            push.b = r.address(solidId(int(l)));
            push.n = glm::ivec4(mLevels[l], 0);
            push.lo = glm::ivec4(mLevels[l - 1], 0);
            const glm::ivec3& n = mLevels[l];
            r.dispatch(KRestrictSolid, &push, uint32_t(n.x + 3) / 4, uint32_t(n.y + 3) / 4, uint32_t(n.z + 3) / 4);
            r.barrier();
        }
        for (int c = 0; c < std::max(1, cycles); ++c)
            vcycle(r, scene, 0);
    }

    gpu::Session mSession;
    glm::ivec3 mDims{0};
    std::vector<glm::ivec3> mLevels;
    std::vector<float> mSpacing;
    std::map<uint64_t, int> mGraphKernels; // a stage's code to its kernel id
    double mSeconds = 0.0;
    float mVoxel = 1.0f;
};
} // namespace

std::unique_ptr<Backend> makeGpuBackend(std::string& why)
{
    if (!gpu::available())
    {
        why = "no GPU renderer is running";
        return nullptr;
    }
    return std::make_unique<GpuBackend>();
}
} // namespace plume
