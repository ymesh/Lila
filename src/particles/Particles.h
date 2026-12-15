#pragma once

#include "core/Export.h"

#include "geo/Mesh.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/**
 * Flurry: particles are the points of a point cloud carrying the standard attributes below, stepped by particle nodes
 * inside a Simulation zone. Names read across to USD, Alembic and Niagara (see kMappings).
 */
namespace lila::particles
{
namespace attr
{
inline constexpr std::string_view kId = "id";             // int, unique within a simulation, never reused
inline constexpr std::string_view kAge = "age";           // float, seconds
inline constexpr std::string_view kLifetime = "lifetime"; // float, seconds
inline constexpr std::string_view kVelocity = "v";        // float3, units per second
inline constexpr std::string_view kMass = "mass";         // float
inline constexpr std::string_view kScale = "pscale";      // float, radius in scene units
inline constexpr std::string_view kOrient = "orient";     // float4 quaternion (x, y, z, w)
inline constexpr std::string_view kAngular = "w";         // float3, radians per second
inline constexpr std::string_view kColor = "Cd";          // float3, linear
inline constexpr std::string_view kAlpha = "Alpha";       // float
inline constexpr std::string_view kState = "state";       // int, State
inline constexpr std::string_view kForce = "force";       // float3, summed by force nodes, cleared by the solver
inline constexpr std::string_view kPrev = "__Pprev";      // float3, position before the solver's last move
inline constexpr std::string_view kFresh = "__fresh";    // bool, born this step: __Pprev holds the birth point
inline constexpr std::string_view kHit = "hit";           // bool, collided during the last Collide
inline constexpr std::string_view kHitPos = "hitP";       // float3
inline constexpr std::string_view kHitNormal = "hitN";    // float3
inline constexpr std::string_view kHitTime = "hitTime";   // float, seconds
inline constexpr std::string_view kHitCount = "hitCount"; // int
inline constexpr std::string_view kStickTri = "stickTri"; // int, triangle of the collider's triangulation
inline constexpr std::string_view kStickBary = "stickBary"; // float3
inline constexpr std::string_view kSlideV = "slideV";
inline constexpr std::string_view kGeneration = "generation"; // int, 0 for emitted particles, parent + 1 for Spawn on Event children     // float3, velocity along the surface while stuck
} // namespace attr

enum class State : int32_t
{
    Free = 0,
    Stuck = 1,
};

/** Detail keys (gn::Geometry::detail) shared by the particle nodes. */
namespace detail
{
inline constexpr const char* kNextId = "particles.nextId";
inline constexpr const char* kDeathPos = "particles.death.P";
inline constexpr const char* kDeathVel = "particles.death.v";
inline constexpr const char* kDeathId = "particles.death.id";
inline constexpr const char* kDeathColor = "particles.death.Cd";
inline constexpr const char* kDeathScale = "particles.death.pscale";
inline constexpr const char* kDeathGeneration = "particles.death.generation";
} // namespace detail

/** One row of the attribute map between Lila and the formats particles leave in. */
struct Mapping
{
    const char* lila;
    const char* usd;
    const char* alembic;
    const char* niagara;
};
LILA_SCENE_API std::span<const Mapping> mappings();

/** Typed views of a particle cloud's standard attributes; binding adds any that are missing with their defaults. */
struct LILA_SCENE_API Cloud
{
    explicit Cloud(geo::Mesh& m);

    size_t size() const { return P.size(); }
    /** Re-reads the spans after points were added. */
    void rebind();

    geo::Mesh& mesh;
    std::span<glm::dvec3> P;
    std::span<int32_t> id, state;
    std::span<float> age, lifetime, mass, pscale, alpha;
    std::span<glm::vec3> v, w, Cd, force;
    std::span<glm::vec4> orient;
};

/** Adds the standard layers with their defaults (mass 1, pscale 1, Alpha 1, Cd white, orient identity). */
LILA_SCENE_API void ensureLayout(geo::Mesh& m);
/** A copy keeping only the points where keep is non-zero, attributes along. */
LILA_SCENE_API geo::Mesh keepPoints(const geo::Mesh& m, std::span<const uint8_t> keep);

/** Stable per-particle random number in [0, 1). */
LILA_SCENE_API double random01(uint32_t id, uint32_t seed, uint32_t salt);
/** A unit vector inside a cone of half-angle `spread` (radians) around axis, from two random numbers. */
LILA_SCENE_API glm::dvec3 coneDirection(const glm::dvec3& axis, double spread, double u1, double u2);
/** Divergence-free noise: the curl of three offset 4D gradient noises. */
LILA_SCENE_API glm::dvec3 curlNoise(const glm::dvec3& p, double time, uint32_t seed);
/** Quaternion q turned by angular velocity w for dt seconds. */
LILA_SCENE_API glm::vec4 integrateOrient(const glm::vec4& q, const glm::vec3& w, double dt);
} // namespace lila::particles
