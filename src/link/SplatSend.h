#pragma once

#include <nlohmann/json.hpp>

#include <string>

/**
 * Sending Gaussian splats to Unreal (SplatSend.cpp): unrealSendSplat writes the splats in Unreal's space, tiled, and
 * LilaLink's importGaussianSplat builds a static mesh per tile (MF_LilaGaussianSplat draws it) and the collision.
 */
namespace lila::link
{
void registerSplatSendCommands();
/** Sends the splats of a gaussianSplat mapping again, unless force is off and nothing they depend on changed; for auto-sync. */
void resendSplatIfChanged(const nlohmann::json& mapping, bool force);
} // namespace lila::link
