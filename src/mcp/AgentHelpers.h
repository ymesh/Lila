#pragma once

#include <string>

namespace lila::mcp
{
/** Puts the folder holding agent_helpers on sys.path (the open workspace's .lila, else the config folder); cheap when it already is. */
void ensureHelperPath();
/** "- agent_helpers.<name>: <summary>" per saved helper. */
std::string helperList();
/** save_helper and the lila://guide/helpers resource. */
void registerAgentHelpers();
} // namespace lila::mcp
