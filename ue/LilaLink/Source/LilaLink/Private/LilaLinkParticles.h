#pragma once

#include "LilaLinkServer.h"

namespace LilaLink
{
/**
 * importParticleCache {position, orient, color, layout, folder, name, place, origin} imports a particle cache Lila baked
 * (float EXR textures, one row per particle and one column per frame, and the layout JSON beside them). Makes
 * MF_LilaParticleCache and M_LilaParticleCache when missing, an instance MI_<name> holding the cache's textures and counts,
 * SM_<name>_Cards (one quad per particle, placed and turned to the camera by the function) and NS_<name>: one mesh
 * particle drawing the cards, its emitter age driving the playback. User parameters Time (seconds added), PlayRate and Loop
 * reach the material. With place, an actor plays it in the level. Returns {system, material, mesh, textures, rows,
 * frames, actor, warnings}.
 */
void AddParticleMethods(TMap<FString, FLilaLinkMethod>& Methods);
} // namespace LilaLink
