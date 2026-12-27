#pragma once

#include "UsdImport.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

/** Importing part of a file: listing its prims, and leaving out the ones not chosen by deactivating them. */
namespace lila::usd
{
/** False for prims built as one piece, whose children can't be chosen on their own: instances, LOD groups and point instancers. */
bool splits(const pxr::UsdPrim& prim);

/**
 * The topmost prims to leave out so that chosen, the prims above them and what they are built from (materials, skeletons,
 * the sources of their references) remain. Paths with no prim are added to warnings; nullopt when none has one.
 */
std::optional<std::vector<pxr::SdfPath>> primsLeftOut(const pxr::UsdStageRefPtr& stage, const std::vector<std::string>& chosen,
                                                      std::vector<std::string>& warnings);

/** Authors active = false on paths in layer. */
void deactivate(const pxr::SdfLayerHandle& layer, const std::vector<pxr::SdfPath>& paths);

/** Reads a variants flag ({'set': 'variant'} or {'/prim/path': {'set': 'variant'}}) into opts. Throws CommandError naming command. */
void readVariants(const std::string& command, const nlohmann::json& variants, ImportOptions& opts);

/** The usdFilePrims command. With the flag keep, the file stays open for the next call, until releaseFilePrims. */
nlohmann::json filePrims(const Args& a);
void releaseFilePrims();
} // namespace lila::usd
