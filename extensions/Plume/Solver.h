#pragma once

// The gas solver on its own: grids, sources and one step, with no scene in sight. Domain space is the plume node's
// local space in cm; voxel (i, j, k) is centred at origin + (i + 0.5, j + 0.5, k + 0.5) * voxel.

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace plume
{
/** A signed distance in a shape's own space, sampled trilinearly; positive outside. Shared by emitters and colliders. */
struct Sdf
{
    glm::ivec3 dims{0};
    glm::dmat4 worldToIndex{1.0}; // the shape's local space to voxel coordinates
    std::vector<float> values;
    float background = 1e6f;

    float sample(const glm::dvec3& local) const;
};

enum class Shape : uint8_t
{
    Sphere,
    Box,
    Cylinder,
    Mesh,        // the mesh's closed volume (sdf)
    MeshSurface, // a shell of thickness around the mesh's surface (sdf)
    Points,      // spheres of radius around points
};

/** Where a source covers: a shape in its own frame, placed in domain space. */
struct Region
{
    Shape shape = Shape::Sphere;
    glm::dmat4 toShape{1.0}; // domain space to the shape's local space
    double radius = 20.0;    // sphere, cylinder and points radius; mesh surface thickness
    double height = 40.0;    // cylinder, along local Y, centred
    glm::dvec3 size{40.0};   // box
    std::shared_ptr<const Sdf> sdf;
    std::vector<glm::dvec3> points; // domain space
    double scale = 1.0;             // the shape's average scale, turning its distances into domain cm
};

struct Emitter
{
    Region region;
    bool add = false;        // add rates per second; otherwise raise to the values
    double smoke = 1.0;
    double fuel = 0.0;
    double temperature = 1.0;
    glm::dvec3 velocity{0.0}; // domain space, cm/s
    double normalSpeed = 0.0; // out from the shape's centre, cm/s
    double noise = 0.0;       // 0..1 breakup of the emission
    double noiseScale = 20.0; // cm
    double noiseSpeed = 1.0;  // per second
    uint64_t seed = 1;
    double strength = 1.0;    // active fraction this step (pulse, frame range, keyed weight)
};

struct Collider
{
    Region region;
    glm::dvec3 velocity{0.0}; // domain space, cm/s
};

enum class ForceKind : uint8_t
{
    Directional,
    Radial,
    Vortex,
    Turbulence,
};

struct Force
{
    ForceKind kind = ForceKind::Directional;
    glm::dvec3 centre{0.0};   // domain space
    glm::dvec3 axis{0, 1, 0}; // domain space, unit: direction for directional, spin axis for vortex
    double strength = 100.0;  // cm/s^2
    double radius = 100.0;    // influence radius, cm; 0 for everywhere
    double falloff = 1.0;     // 0 hard edge, 1 smooth to the radius
    double scale = 30.0;      // turbulence size, cm
    uint64_t seed = 1;
};

enum class Advection : uint8_t
{
    SemiLagrangian,
    MacCormack,
};

/** Every solver setting: the domain node's attributes, in domain space. */
struct Params
{
    glm::ivec3 dims{32};
    double voxel = 5.0;             // cm
    glm::dvec3 origin{0.0};         // corner of voxel (0, 0, 0)
    glm::dvec3 up{0, 1, 0};         // domain space
    bool closedFloor = true;        // the -Y face is a wall; the rest are open
    bool closedSides = false;       // the X and Z faces are walls
    Advection advection = Advection::MacCormack;
    int pressureCycles = 3;         // multigrid V-cycles per step
    double buoyancy = 160.0;        // cm/s^2 per unit of temperature
    double smokeWeight = 10.0;      // cm/s^2 per unit of density, downward
    glm::dvec3 wind{0.0};           // cm/s the air drifts toward
    double windInfluence = 0.0;     // per second
    double vorticity = 0.3;         // confinement strength
    double turbulence = 0.0;        // cm/s^2 of curl noise where there is smoke or heat
    double turbulenceScale = 30.0;  // cm
    double turbulenceSpeed = 0.5;   // per second
    double smokeDissipation = 0.05; // per second
    double cooling = 0.6;           // temperature loss per second
    double velocityDamping = 0.05;  // per second
    double fuelDissipation = 0.2;   // unburnt fuel loss per second
    double ignition = 0.3;          // fuel burns above this temperature
    double burnRate = 4.0;          // share of the fuel burnt per second when hot
    double burnHeat = 3.0;          // temperature gained per unit of fuel burnt
    double burnSmoke = 0.6;         // smoke made per unit of fuel burnt
    double expansion = 2.0;         // gas made per unit of fuel burnt, per second, pushing outward
    double flameDecay = 6.0;        // flame lost per second
    double flameGain = 6.0;         // flame per unit of fuel burnt per second
    uint64_t seed = 1;

    size_t cells() const { return size_t(dims.x) * dims.y * dims.z; }
};

/** Where in a step a graph's nodes run. */
enum class Stage : uint8_t
{
    Solids,
    Emit,
    Advect,
    Burn,
    Forces,
    Dissipate,
};
inline constexpr int kStageCount = 6;

struct Program;
struct ProgramValues;
struct State;

/** What the scene puts in for one step. */
struct Inputs
{
    /** The domain's graph, when it has one, and its values this frame (Program.h). */
    std::shared_ptr<const Program> program;
    std::shared_ptr<const ProgramValues> values;
    /** Custom grids the flow carries. */
    std::array<bool, 4> carried{};
    /** Runs a stage of the graph on a CPU state; the CPU backend sets it. */
    std::function<void(Stage, State&)> graph;

    std::vector<Emitter> emitters;
    std::vector<Collider> colliders;
    std::vector<Force> forces;
};

/** The simulation's state: cell-centred scalars and face velocities (MAC). */
struct State
{
    glm::ivec3 dims{0};
    std::vector<float> density, temperature, fuel, flame;
    std::vector<float> u, v, w; // faces normal to X ((nx+1) * ny * nz), Y and Z
    std::vector<uint8_t> solid;
    std::vector<std::vector<float>> custom; // a graph's own grids
    std::vector<float> pressure; // kept between steps as the next solve's first guess
    double seconds = 0.0;
    int64_t steps = 0;

    void reset(const glm::ivec3& d);
    size_t cell(int i, int j, int k) const { return size_t(i) + size_t(dims.x) * (size_t(j) + size_t(dims.y) * k); }
    size_t bytes() const;
    /** Cell-centred velocity, cm/s, averaged from the faces. */
    std::vector<glm::vec3> cellVelocity() const;
};

/** Whether the pressure solve may halve a grid: every side even and more than 4 cells. */
bool canCoarsen(const glm::ivec3& n);
/** Smoothing sweeps that solve the coarsest grid, by its size. */
int coarsestSweeps(const glm::ivec3& n);
/** Grid sides rounded up to multiples of 8 (16 from 96 up), so the pressure solve coarsens far enough to converge. */
glm::ivec3 solverDims(const glm::ivec3& wanted);

/** Seeded gradient noise in [-1, 1], the same on every machine; lattice cells one unit apart. */
float gradientNoise(uint64_t seed, const glm::vec3& p);

/** The voxel box a region reaches, clamped to the grid; false when it misses. */
bool regionVoxels(const Region& r, const Params& p, glm::ivec3& lo, glm::ivec3& hi);

/** Shape coverage of a domain point, 0 outside to 1 inside, softened over about one voxel. */
double coverage(const Region& r, const glm::dvec3& p, double voxel);

/** One step of dt seconds on the CPU. */
void step(const Params& p, const Inputs& in, State& s, double dt);

/** The steps one after another: emit, advect, burn, forces, project, dissipate. Exposed for tests. */
namespace stages
{
void markSolids(const Params& p, const Inputs& in, State& s);
void emit(const Params& p, const Inputs& in, State& s, double dt);
void advect(const Params& p, State& s, double dt, const std::array<bool, 4>& carried = {});
/** Adds cell accelerations to the faces between them. */
void accelerate(State& s, const std::vector<glm::vec3>& accel, double dt);
/** Burns fuel; writes the expansion (target divergence, per second) per cell into expansion. */
void burn(const Params& p, State& s, double dt, std::vector<float>& expansion);
void forces(const Params& p, const Inputs& in, State& s, double dt);
/** Makes the velocity divergence free apart from expansion. Returns the residual's largest magnitude, per second. */
double project(const Params& p, const Inputs& in, State& s, const std::vector<float>& expansion);
void dissipate(const Params& p, State& s, double dt);
/** Largest divergence (per second) over the fluid cells, for tests. */
double maxDivergence(const Params& p, const State& s, const std::vector<float>* expansion = nullptr);
} // namespace stages
} // namespace plume
