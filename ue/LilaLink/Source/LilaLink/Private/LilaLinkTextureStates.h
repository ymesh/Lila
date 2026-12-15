#pragma once

#include "LilaLinkMethods.h"

namespace LilaLink
{
/** textureStates: MF_<Set>_States and M_<Set>_States for a texture set's state atlases, with the driving skeleton curves flagged as material curves. */
void AddTextureStatesMethods(TMap<FString, FLilaLinkMethod>& Methods);
} // namespace LilaLink
