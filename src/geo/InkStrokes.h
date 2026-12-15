#pragma once

#include "core/Export.h"
#include "geo/Mesh.h"

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace lila::geo::ink
{
/** The edge attribute (float, above 0.5 marked) that marked strokes follow. */
inline constexpr std::string_view kMarkedAttr = "inkEdge";

enum class StrokeKind : uint8_t
{
    Silhouette,
    Crease,
    Border,
    Marked,
};

struct StrokeOptions
{
    bool silhouettes = true;
    bool creases = true;
    bool borders = true;
    bool marked = true;
    double creaseAngle = 40.0; // degrees between the faces' normals
};

/** A chained line on a mesh, in its object space. */
struct Stroke
{
    std::vector<glm::dvec3> points;
    std::vector<glm::dvec3> normals; // the smooth surface's, per point
    StrokeKind kind = StrokeKind::Silhouette;
    bool closed = false;
};

/**
 * What a mesh's strokes need that does not change with the view: its triangles (polygons fanned), smooth point normals,
 * and the crease, border and marked edges. Build once per mesh and reuse while it holds.
 */
struct StrokeMesh
{
    std::vector<glm::dvec3> positions;
    std::vector<glm::dvec3> normals; // per point, area weighted
    std::vector<glm::uvec3> triangles;
    struct Edge
    {
        uint32_t a, b;
        StrokeKind kind;
    };
    std::vector<Edge> edges;
    /** Shading normals per triangle corner, split at hard edges: silhouettes follow them. */
    std::vector<std::array<glm::vec3, 3>> cornerNormals;
    /** Edges between two triangles whose normals split there: a silhouette can run along them. */
    struct HardEdge
    {
        uint32_t a, b;
        uint32_t t0, t1;
        bool drawn = false; // already a crease, border or marked edge
    };
    std::vector<HardEdge> hardEdges;
    /** Per triangle, bit k set when its edge k (corner k to k + 1) is hard. */
    std::vector<uint8_t> hardSides;
};

LILA_SCENE_API std::shared_ptr<const StrokeMesh> prepare(const Mesh& mesh, const StrokeOptions& o);

/**
 * The same from a triangle list whose vertices may be split (at seams and hard edges), with their shading normals:
 * points at one position are welded first. Borders are edges with one triangle, creases come from the triangles' normals, and nothing is marked.
 */
LILA_SCENE_API std::shared_ptr<const StrokeMesh> prepareTriangles(std::span<const glm::vec3> positions, std::span<const glm::vec3> normals,
                                                                  std::span<const uint32_t> indices, const StrokeOptions& o);

/**
 * The mesh's strokes seen from eye (object space): its fixed edges, and with silhouettes where the smooth surface turns
 * from facing the eye to facing away, interpolated across each triangle so the line follows the curve, not the edges.
 * An orthographic view passes its direction (eye to scene) instead of an eye position. Strokes are chained end to end.
 */
LILA_SCENE_API std::vector<Stroke> strokes(const StrokeMesh& mesh, const StrokeOptions& o, const glm::dvec3& eye, bool ortho,
                                           const glm::dvec3& viewDir);
} // namespace lila::geo::ink
