#include "ui/ReferenceStatesUi.h"

#include "io/ReferenceStates.h"
#include "scene/Graph.h"
#include "ui/Actions.h"
#include "ui/MarkingMenu.h"
#include "ui/Menus.h"
#include "ui/Icons.h"
#include "ui/Outliner.h"

#include <QAction>
#include <QMenu>

#include <algorithm>
#include <unordered_set>

namespace lila::ui::referenceStates
{
using json = nlohmann::json;

const std::vector<StateAction>& all()
{
    static const std::vector<StateAction> list = {
        {"reference.loadFull", "Load Full", "cube", "Load the selected references as real objects you can edit.", {{"state", "full"}}},
        {"reference.showProxy", "Show Proxy", "cube-3d-sphere",
         "Show the selected references as a simplified copy, for display only. You can move, hide and parent it, and the objects "
         "follow when you load them. Clears undo.",
         {{"state", "proxy"}}},
        {"reference.unload", "Unload", "box", "Show the selected references as bounding boxes and free the memory they use. Clears undo.", {{"state", "unloaded"}}},
        {"reference.loadOnly", "Load Only This", "focus-2", "Load the selected references in full, and show every other loaded one as a proxy. Clears undo.",
         {{"state", "full"}, {"only", true}}},
    };
    return list;
}

namespace
{
bool selectionInReference()
{
    const scene::Graph& g = scene::Graph::current();
    if (io::refs::all().empty())
        return false;
    // Whether anything below a selected group is in a reference, walking up from the references' few top objects.
    const std::unordered_set<scene::NodeId> selected(g.selection().begin(), g.selection().end());
    if (std::ranges::any_of(selected, [](scene::NodeId id) { return io::refs::of(id) != nullptr; }))
        return true;
    for (scene::NodeId id : selected)
        for (scene::NodeId d : g.descendants(id))
            if (io::refs::of(d))
                return true;
    return false;
}
} // namespace

void registerUi()
{
    outliner::addLoadMenu({.standInType = io::refs::kStandInType, .fill = [](QMenu* menu, const std::vector<scene::NodeId>& targets, const std::string& current) {
                               json paths = json::array();
                               for (scene::NodeId id : targets)
                                   paths.push_back(scene::Graph::current().path(id));
                               for (const StateAction& s : all())
                               {
                                   json call = s.call;
                                   call["args"] = paths;
                                   QAction* a = menu->addAction(icon(s.icon), s.label, [call] { actions::run(json{{"command", "referenceState"}, {"args", call}}); });
                                   a->setToolTip(s.doc);
                                   a->setCheckable(true);
                                   a->setChecked(s.call["state"] == current);
                               }
                           }});
    json rows = json::array();
    for (const StateAction& s : all())
    {
        const bool only = s.call.contains("only");
        actions::add({.id = s.id,
                      .label = s.label,
                      .category = "References",
                      .enabled = selectionInReference,
                      .doc = s.doc,
                      .python = "referenceState(state=\"" + s.call["state"].get<std::string>() + "\"" + (only ? ", only=True)" : ")"),
                      .command = "referenceState",
                      .call = s.call,
                      .icon = s.icon,
                      .keywords = {"reference", "proxy", "load", "unload", "lightweight"}});
        rows.push_back({{"label", s.label}, {"action", s.id}});
    }
    markingMenus::addItem({.menu = "viewportObject",
                           .slot = "overflow",
                           .item = {{"label", "Reference Loading"}, {"children", {{"overflow", rows}}}},
                           .shown = selectionInReference});
}
} // namespace lila::ui::referenceStates
