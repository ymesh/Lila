#pragma once

#include <nlohmann/json.hpp>

#include <vector>

/** The actions that choose how much of a reference is loaded, for the menus, the Outliner and the Reference Editor. */
namespace lila::ui::referenceStates
{
struct StateAction
{
    const char* id;
    const char* label;
    const char* icon;
    const char* doc;
    nlohmann::json call; // referenceState's flags
};
const std::vector<StateAction>& all();

void registerUi();
} // namespace lila::ui::referenceStates
