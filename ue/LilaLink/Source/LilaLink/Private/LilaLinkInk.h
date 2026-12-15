#pragma once

#include "LilaLinkServer.h"

namespace LilaLink
{
/**
 * setInk {sets: [{name, width, innerWidth, outline, contour, crease, creaseAngle, contourThreshold, color, opacity,
 * defaultMember, stencilMask}], objects: [{id, stencil}], folder?} sends Lila's Line Sets to the open level:
 *   - MF_LilaInk (lines from scene depth, world normals and custom stencil, drawn over the scene colour) and M_LilaInk, the
 *     post process material on it, are made in the masters folder when missing;
 *   - each set becomes MI_LilaInk_<name>, a blendable of the unbound PostProcessVolume labelled LilaInk (made when missing),
 *     on a parent of its own (M_LilaInk, M_LilaInk_2 ...), as Unreal blends instances of one parent into one;
 *   - objects are the placed actors (tag LilaNode:<id>) whose Line Sets differ from the default: their primitives render
 *     custom depth with that stencil, which sets with stencilMask read.
 * One undo transaction. Returns {volume, instances, objects, warnings}.
 *
 * inkMaterials {regenerate?}: MF_LilaInk and M_LilaInk. Returns {function, material, created, warnings}.
 */
void AddInkMethods(TMap<FString, FLilaLinkMethod>& Methods);
} // namespace LilaLink
