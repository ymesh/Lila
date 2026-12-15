#pragma once

#include "core/Export.h"

#include "geo/Mesh.h"

#include <glm/glm.hpp>

#include <string>
#include <string_view>
#include <vector>

/**
 * Proxy normals: shading normals taken from a soft stand-in for the mesh (its blurred hull, a sphere, a capsule or
 * another mesh), so stylized hair, faces and foliage shade as one simple volume instead of their many small forms.
 */
namespace lila::geo
{
enum class ProxySource : uint8_t
{
    Hull,    // the mesh blurred into a soft blob
    Sphere,  // round the mesh's centre
    Capsule, // round the mesh's long axis
    Mesh,    // the closest point of another mesh
};

LILA_SCENE_API const char* proxySourceName(ProxySource s);

struct ProxyNormalOptions
{
    ProxySource source = ProxySource::Hull;
    /** Hull: blur radius, cm. 0 picks a fifth of the mesh's size. */
    double smoothness = 0.0;
    /** 0 keeps the mesh's own normals, 1 takes the proxy's. */
    double mix = 1.0;
    /** Colour set whose red scales mix per corner (paint where the proxy applies); empty for everywhere. */
    std::string weightSet;
    /** Mesh source, and the matrix taking it into the mesh's space. */
    const Mesh* mesh = nullptr;
    glm::dmat4 meshToTarget{1.0};
};

/** The proxy's normal at each point (pointCapacity long; dead points get zero). */
LILA_SCENE_API std::vector<glm::vec3> proxyPointNormals(const Mesh& mesh, const ProxyNormalOptions& o);

/** Writes corner normals blended from the mesh's own toward the proxy's. */
LILA_SCENE_API void applyProxyNormals(Mesh& mesh, const ProxyNormalOptions& o);

/** Colour set the outline normals go in. */
inline constexpr std::string_view kOutlineNormalSet = "outlineNormal";

/**
 * Smooth normals, one per point and so never split at hard edges or seams, written as data colour set rgb (n * 0.5 +
 * 0.5, object space). An inverted hull outline pushes along them, so it stays closed where the shading normals split.
 */
LILA_SCENE_API void writeOutlineNormals(Mesh& mesh, std::string_view set = kOutlineNormalSet);

/**
 * The inverted hull outline of a mesh: pushed out along its outline normals by width (times weightSet's red), faces
 * turned inside out so only the back shows past the silhouette, and the outline normals its only colour set, so
 * engines read them as the vertex colour.
 */
LILA_SCENE_API Mesh outlineHull(const Mesh& in, double width, const std::string& weightSet = {});
} // namespace lila::geo
