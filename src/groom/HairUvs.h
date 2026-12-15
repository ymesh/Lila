#pragma once

#include "core/Export.h"
#include "geo/Mesh.h"

namespace lila::groom
{
/**
 * Hair UVs on a groom shell (or a mesh carrying its groomShell colours): uv0 with V from root (0) to tip (1) along the
 * locks and U around the up axis through the mesh's centre, cut at the back. Hair textures, gradients and the toon hair
 * band then run along the locks. False when the mesh has no groomShell colours.
 */
LILA_SCENE_API bool hairUvs(geo::Mesh& mesh, bool zUp);

/** hairUvsModifier: hairUvs live, under a groom shell's other modifiers. */
LILA_SCENE_API void registerHairUvsModifier();
} // namespace lila::groom
