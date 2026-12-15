#pragma once

#include "LilaLinkServer.h"

namespace LilaLink
{
/**
 * importGaussianSplat {file, folder, name, label, collision: [shapes], collisionOrigin: [x, y, z]}: the .lilasplat Lila
 * writes, one static mesh per tile (SM_<name>_<tile>, its LODs included) drawn by M_LilaGaussianSplat on
 * MF_LilaGaussianSplat, each placed on a StaticMeshActor in the Lila/<label> folder; tiles no longer sent are removed.
 * The collision shapes ({box, center, x, y, z, size} or {points}) go on SM_<name>_Collision, placed hidden in game and
 * blocking all. Returns {tiles, splats, collisionShapes, assets, warnings}.
 */
void AddSplatMethods(TMap<FString, FLilaLinkMethod>& Methods);
} // namespace LilaLink
