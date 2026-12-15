#pragma once

#include "LilaLinkServer.h"

namespace LilaLink
{
/**
 * placePlume {files, grids, startFrame, frameRate, folder, name, label, centre, axes, resolution, densityScale, scatterColor,
 * absorptionColor, anisotropy, fireGrid, fireIntensity, fireTemperature, fireTint, temperatureRange} imports one .vdb per frame
 * as one animated Sparse Volume Texture (attributes A: R density, G flame, B temperature), makes MF_LilaPlume and M_LilaPlume
 * when missing, a material instance with the plume's settings, and plays it in a loop at frameRate on a HeterogeneousVolume
 * labelled label (reused when there is one). centre, axes and resolution are the full grid's centre, voxel axes and size in
 * Unreal space. Returns {actor, texture, material, frames, channels, startFrame, warnings}.
 *
 * plumeFlipbook {textures: {color?, emissive?, normal?, motion?}, columns, rows, frames, frameRate, motionScale, folder, name}
 * imports the sheets (colour and emissive sRGB, normal and motion linear), makes MF_LilaFlipbookMotion and
 * M_LilaPlumeFlipbook (translucent, for Niagara sprites) when missing and an instance with the sheets and counts.
 * Returns {material, function, textures, warnings}.
 */
void AddPlumeMethods(TMap<FString, FLilaLinkMethod>& Methods);
} // namespace LilaLink
