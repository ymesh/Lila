#pragma once

#include "CoreMinimal.h"

class UMaterial;

namespace LilaLink
{
/**
 * M_LilaOutline on MF_LilaOutline in the masters folder, built when created or bRebuild: an Unlit inverted hull outline.
 * MF_LilaOutline reads Lila's outline normals from the vertex colour (rgb = n * 0.5 + 0.5, object space), pushes the
 * hull out along them by OutlineWidth (cm, on top of the width Lila built in), optionally growing with camera distance,
 * and gives the OutlineColor. Null when it can't be made.
 */
UMaterial* OutlineMaterial(bool bRebuild, TArray<FString>& OutCreated, TArray<FString>& OutWarnings);
} // namespace LilaLink
