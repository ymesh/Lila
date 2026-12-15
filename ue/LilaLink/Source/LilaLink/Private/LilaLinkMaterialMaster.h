#pragma once

#include "CoreMinimal.h"

class UMaterial;
class UMaterialFunction;

/**
 * The graph behind the materials Lila makes. MF_LilaMaterialCore is the maths on sampled values, without parameters.
 * MF_LilaMaterial holds the parameters and samples and calls it: drop it into your own material, and Lila's instances
 * drive that one by name. A generated master has the same parameters in its own graph, since a parameter in a called
 * function hides the master's default of the same name.
 *
 * Each map has a static switch (UseBaseColorMap), so a map nobody sets costs no sample, and an instance adds a shader
 * permutation only when its set of maps differs from its parent's.
 */
namespace LilaLink
{
/** MF_LilaMaterial, built or upgraded with MF_LilaMaterialCore when needed; null when either can't be made. */
UMaterialFunction* MaterialFunction(bool bRebuild, TArray<FString>& OutCreated);

/** Clears Material's graph and gives it every parameter at its neutral value, wired through MF_LilaMaterialCore. False with no core. */
bool BuildMaster(UMaterial* Material, TArray<FString>& OutCreated);

/** Points a master's call at the core again after the function was deleted from the project. True when it had lost it. */
bool RestoreCore(UMaterial* Material, TArray<FString>& OutCreated);

/** Adds the core inputs a master built by an older LilaLink lacks, as parameters at their neutral value. True when it changed. */
bool UpgradeMaster(UMaterial* Material, TArray<FString>& OutCreated);
} // namespace LilaLink
