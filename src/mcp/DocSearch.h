#pragma once

#include "core/Export.h"

#include <string>

namespace lila::mcp
{
/** The best matches for query among command docs, guide sections and examples, as text for an agent. */
LILA_SCENE_API std::string searchDocs(const std::string& query, int count = 6);
/** The search_docs tool. */
void registerDocSearch();
} // namespace lila::mcp
