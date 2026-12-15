#pragma once

#include "core/Export.h"

#include "geo/Mesh.h"

#include <glm/vec4.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lila::scene
{
class Graph;
}

/** Material to vertex colours: each corner gets its material's value averaged over the part of its face nearest it. */
namespace lila::vcolor
{
enum class MaterialMap : uint8_t
{
    BaseColor,
    Roughness,
    Metallic,
    Emissive,
    Opacity,
};
LILA_SCENE_API std::optional<MaterialMap> materialMapFromName(std::string_view name);

/** Where corners of one point keep their own colour instead of sharing one. */
enum class MaterialSplit : uint8_t
{
    /** Where the material changes. */
    Material,
    /** Nowhere: one colour per point. */
    None,
    /** Everywhere: each corner keeps the colour of its own face. */
    Faces,
};
LILA_SCENE_API std::optional<MaterialSplit> materialSplitFromName(std::string_view name);

struct MaterialBakeOptions
{
    MaterialMap map = MaterialMap::BaseColor;
    MaterialSplit split = MaterialSplit::Material;
    /** Most samples along each side of a corner's region; fewer where its texture footprint is small. */
    int maxSamples = 8;
    int uvSet = 0;
};

/**
 * One linear colour per corner id (scalar maps in every channel). Materials are read from the graph's material nodes by
 * the mesh's slot names; anything it had to do without (unreadable textures, missing UVs) is appended to warnings.
 */
LILA_SCENE_API std::vector<glm::vec4> materialCorners(scene::Graph& g, const geo::Mesh& mesh, const MaterialBakeOptions& o,
                                                      std::vector<std::string>& warnings);
} // namespace lila::vcolor
