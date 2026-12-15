#pragma once

#include "Solver.h"

#include <lila/Extension.h>
#include <lila/Graph.h>
#include <lila/Node.h>

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace lila::ui
{
struct ViewInfo;
}

namespace plume
{
using json = nlohmann::json;

inline constexpr const char* kDomainType = "plume";
inline constexpr const char* kEmitterType = "plumeEmitter";
inline constexpr const char* kColliderType = "plumeCollider";
inline constexpr const char* kForceType = "plumeForce";
/** The output plug sources connect from, into the domain's emitters, colliders or forces array. */
inline constexpr const char* kOutAttr = "outPlume";

/** The view overlay of the wire shapes of domains and sources. */
inline constexpr const char* kGuidesOverlay = "plume.guides";

/** Prefs (file "general"). */
inline constexpr const char* kCacheMbPref = "/plume/cacheMB";

enum class Source : uint8_t
{
    Simulate,
    Files,
};

enum class Device : uint8_t
{
    Auto,
    Gpu,
    Cpu,
};

enum class FireSource : uint8_t
{
    Flame,
    Temperature,
};

/** Attribute access by name; throws std::invalid_argument for a missing attr. */
double num(const lila::scene::Node& n, const char* name);
int64_t whole(const lila::scene::Node& n, const char* name);
bool flag(const lila::scene::Node& n, const char* name);
glm::dvec3 vec(const lila::scene::Node& n, const char* name);
std::string str(const lila::scene::Node& n, const char* name);
int attrIndex(const lila::scene::Node& n, const char* name);

bool isDomain(const lila::scene::Node& n);
/** Plays the timeline from the domain's first frame. */
void playFromStart(const lila::scene::Node& domain);
/** Runs plumeCreate as the UI does: the effect ends up framed and playing. A drop's view reframes only when the box isn't all in it. */
void addEffect(nlohmann::json call, const lila::ui::ViewInfo* dropView = nullptr);
/** Sources connected into a domain's array attr ("emitters", "colliders", "forces"), in element order. */
std::vector<lila::scene::NodeId> connected(lila::scene::Graph& g, lila::scene::NodeId domain, const char* array);
/** The domains a source feeds. */
std::vector<lila::scene::NodeId> domainsOf(lila::scene::Graph& g, lila::scene::NodeId source);
/** Connects a source's outPlume into the domain's matching array. */
void connectSource(lila::scene::Graph& g, lila::scene::NodeId source, lila::scene::NodeId domain);

/** The domain box in its local space: from (-x/2, 0, -z/2) to (x/2, y, z/2), voxel-aligned. */
struct Box
{
    glm::dvec3 lo{0.0}, hi{0.0};
    glm::ivec3 dims{0};
    double voxel = 1.0;
};
Box domainBox(const lila::scene::Node& domain);

/** Shading of one domain, from its attributes. */
struct Look
{
    glm::vec3 smokeColor{0.5f};
    float smokeDensity = 0.1f;   // per cm at density 1
    float absorption = 0.2f;
    float anisotropy = 0.2f;
    FireSource fireSource = FireSource::Flame;
    float fireIntensity = 1.0f;
    float fireTemperature = 1900.0f;
    glm::vec3 fireTint{1.0f};
    float temperatureRange = 3.0f;
};
Look lookOf(const lila::scene::Node& domain);

/** Radiance per cm at full heat and fire intensity 1: a 30 cm flame glows without clipping to white. */
inline constexpr float kFireRadiance = 0.05f;

/** One frame as the cache keeps it: the grids cropped to where anything is, as half floats. */
struct Frame
{
    int64_t frame = 0;
    uint64_t hash = 0;
    glm::ivec3 dims{0};             // the whole domain
    glm::ivec3 lo{0}, size{0};      // the crop, in voxels
    double voxel = 1.0;
    glm::dvec3 origin{0.0};         // domain space corner of voxel (0, 0, 0)
    std::vector<uint16_t> density, temperature, flame;
    std::vector<uint16_t> velocity; // xyz per voxel, cm/s
    float peakDensity = 0.0f, peakTemperature = 0.0f, peakFlame = 0.0f;
    /** Voxel coordinates (lo onward) to domain space when they aren't the domain's own grid: a file's transform. */
    std::optional<glm::dmat4> indexToDomain;

    size_t bytes() const { return (density.size() + temperature.size() + flame.size() + velocity.size()) * 2 + sizeof(Frame); }
    size_t voxels() const { return size_t(size.x) * size.y * size.z; }
    /** Index within the crop. */
    size_t at(int i, int j, int k) const { return size_t(i) + size_t(size.x) * (size_t(j) + size_t(size.y) * k); }
    std::vector<float> decode(const std::vector<uint16_t>& h) const;
    std::vector<glm::vec3> decodeVelocity() const;
    /** Domain space of crop voxel (i, j, k)'s centre, as a matrix from crop index space. */
    glm::dmat4 cropToDomain() const;
    /** Whole-grid voxel coordinates to domain space; the crop starts at lo in it. */
    glm::dmat4 lattice() const;
};

/** Makes a cache frame from full grids (the solver's), cropped and packed. */
std::shared_ptr<const Frame> packFrame(int64_t frame, uint64_t hash, const Params& p, const std::vector<float>& density,
                                       const std::vector<float>& temperature, const std::vector<float>& flame,
                                       const std::vector<glm::vec3>* velocity);

/** Everything the solver needs for one frame, sampled from the scene. */
struct FrameInputs
{
    Params params;
    Inputs inputs;
    /** World space source positions, for velocity inheritance between frames. */
    std::vector<glm::dvec3> emitterWorld;
    std::vector<double> inherit;
    int substeps = 1;
    double dt = 1.0 / 30.0; // seconds per step
    uint64_t hash = 0;
};

/** Samples the domain and its sources at the graph's current (evaluated) time. Throws std::invalid_argument when unusable. */
FrameInputs sampleInputs(lila::scene::Graph& g, lila::scene::NodeId domain, int64_t frame);
/** Nodes sampling reads: the domain, its sources and the meshes they name. */
std::vector<lila::scene::NodeId> inputNodes(lila::scene::Graph& g, lila::scene::NodeId domain);
/** Inputs part way from a to b (emitter, collider and force placement), for substeps. */
Inputs lerpInputs(const Inputs& a, const Inputs& b, double t);

/** A solver backend: the CPU reference or the GPU kernels. */
class Backend
{
public:
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    virtual void reset(const Params& p) = 0;
    virtual void step(const Params& p, const Inputs& in, double dt) = 0;
    /** The grids at the end of the last step. */
    virtual void read(std::vector<float>& density, std::vector<float>& temperature, std::vector<float>& flame, std::vector<glm::vec3>& velocity) = 0;
    virtual double seconds() const = 0;
};
std::unique_ptr<Backend> makeCpuBackend();
/** Null with why when the GPU can't run it (no renderer, missing kernels). */
std::unique_ptr<Backend> makeGpuBackend(std::string& why);

/** Domain-level status for the UI and plumeInfo. */
struct Status
{
    std::string device;       // "GPU", "CPU", or "" before the first step
    std::string deviceNote;   // why the CPU ran when the GPU was asked for
    int64_t cachedFrom = 0, cachedTo = -1;
    int64_t liveFrame = 0;
    bool simulating = false;
    int64_t target = 0;
    double msPerStep = 0.0;
    size_t cacheBytes = 0;
    glm::ivec3 dims{0};
    std::string error;
};

// Simulation driver (Sim.cpp) ----------------------------------------------------------------------------------------

/** The frame to draw for a domain at the current time: cached, or the newest earlier one while it catches up. */
std::shared_ptr<const Frame> frameToDraw(lila::scene::Graph& g, lila::scene::NodeId domain);
/** Simulates up to frame on this thread (main), reporting progress. Throws on failure. */
void simulateTo(lila::scene::Graph& g, lila::scene::NodeId domain, int64_t frame);
/** The cached frame, simulating it first when needed. */
std::shared_ptr<const Frame> frameAt(lila::scene::Graph& g, lila::scene::NodeId domain, int64_t frame);
/** The frame if it is simulated or on disk; never simulates or moves time, so evaluation may call it. */
std::shared_ptr<const Frame> storedFrame(lila::scene::Graph& g, lila::scene::NodeId domain, int64_t frame);
void clearCache(lila::scene::Graph& g, lila::scene::NodeId domain);
Status status(lila::scene::Graph& g, lila::scene::NodeId domain);
/** Frame of a time in seconds, and the scene's frame rate. */
int64_t frameOf(double seconds);
double fps();
void registerDriver(lila::ext::Context& ctx);

// Files (Vdb.cpp) --------------------------------------------------------------------------------------------------

/** The file for a frame of a sequence pattern: #### or $F4 style padding, or %04d. A path without one is the same every frame. */
std::filesystem::path framePath(const std::string& pattern, int64_t frame);
struct VdbGrids
{
    std::string density = "density", temperature = "temperature", flame = "flames", velocity = "vel";
};
/** Writes one frame (density, temperature, flames, vel) as a VDB in world space (cm). */
void writeVdb(const std::filesystem::path& file, const Frame& f, const glm::dmat4& domainWorld, const VdbGrids& names);
/** Reads one frame of grids into a cache frame; the file's world space times scale is the domain's space. Throws std::runtime_error. */
std::shared_ptr<const Frame> readVdb(const std::filesystem::path& file, const VdbGrids& names, double scale);

// Flipbooks (Flipbook.cpp) -------------------------------------------------------------------------------------------

struct FlipbookOptions
{
    int64_t start = 1, end = 32;
    int columns = 0, rows = 0; // 0: square-ish from the frame count
    int cell = 256;            // pixels per frame
    /** View: a camera node, else an axis looking at the domain. */
    std::string camera;
    glm::dvec3 axis{0, 0, -1};
    int loopFrames = 0;        // crossfade the last frames into the first
    double motionScale = 0.0;  // cm/s mapped to full motion vector range; 0 picks from the content
    bool color = true, emissive = true, normal = true, motion = true;
    /** The smoke lit from each of the six view axes, for lighting the sprite in a game engine. */
    bool sixWay = false;
    double lightAzimuth = 45.0, lightElevation = 45.0; // degrees, the key light for the lit colour
    std::string format = "png";
};
/** Renders the sheets; returns the files written and the metadata (rows, columns, frames, motion scale). */
json renderFlipbook(lila::scene::Graph& g, lila::scene::NodeId domain, const std::filesystem::path& base, const FlipbookOptions& o);

// Box volumes (Box.cpp) ---------------------------------------------------------------------------------------------

/** A sequence written as one atlas per frame: Z slices tiled left to right, then top to bottom, BGRA8 (R density, G heat). */
struct BoxAtlas
{
    glm::ivec3 dims{1};      // voxels along the box's axes
    int columns = 1, rows = 1, width = 1, height = 1, frames = 0;
    /** The density a full R channel stands for; R holds the square root of density over it. */
    float peakDensity = 0.0f;
    /** World space: the box's corner and its three full edges, along the grid's X, Y and Z. */
    glm::dvec3 corner{0.0};
    std::array<glm::dvec3, 3> axes{};
};
/** Slices per atlas row that keep its longer side shortest. */
int boxColumns(const glm::ivec3& dims);
/** Resamples the frames into the union of their crops, at most maxVoxels along its longest side, and writes every layer to file. */
BoxAtlas writeBoxAtlas(const std::vector<std::shared_ptr<const Frame>>& frames, const glm::dmat4& world, const Look& look, int maxVoxels,
                       const std::filesystem::path& file);

// Presets (Presets.cpp) ----------------------------------------------------------------------------------------------

struct Preset
{
    std::string id, label, doc;
    json domain;                // attr name to value
    std::vector<json> emitters; // each attr name to value, plus "name"
    std::vector<json> forces;
};
const std::vector<Preset>& presets();
const Preset* findPreset(const std::string& id);
/** Sets attrs from JSON (numbers, bools, strings, [x,y,z]) through the command layer, so it undoes. */
void applyAttrs(lila::scene::Graph& g, lila::scene::NodeId node, const json& attrs);

// Registration -------------------------------------------------------------------------------------------------------

bool registerTypes(lila::ext::Context& ctx);
void registerCommands(lila::ext::Context& ctx);
void registerGraphCommands(lila::ext::Context& ctx);
void registerToolkit(lila::ext::Context& ctx);
void registerDisplay(lila::ext::Context& ctx);
void registerUi(lila::ext::Context& ctx);
void registerLink(lila::ext::Context& ctx);
void registerGnNodes(lila::ext::Context& ctx);
} // namespace plume
