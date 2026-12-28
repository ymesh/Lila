// Assets of a live stage that aren't loaded in full: what clicking their stand-ins selects, and the actions that load them.

#include "OpenUsd.h"
#include "UsdBackend.h"

#include <lila/Command.h>
#include <lila/Graph.h>
#include <lila/Node.h>
#include <lila/Outliner.h>
#include <lila/ProxySets.h>
#include <lila/UI.h>
#include <lila/Viewport.h>

#include <QAction>
#include <QMenu>

#include <algorithm>
#include <optional>

namespace lila::usd
{
using json = nlohmann::json;

namespace
{
using scene::Graph;
using scene::NodeId;

struct StateAction
{
    const char* id;
    const char* label;
    const char* icon;
    const char* doc;
    json call;
};

const std::vector<StateAction>& stateActions()
{
    static const std::vector<StateAction> all = {
        {"usd.loadFull", "Load Full", "cube", "Load the selected USD assets as real objects you can edit.", {{"state", "full"}}},
        {"usd.showProxy", "Show Proxy", "cube-3d-sphere",
         "Show the selected USD assets as their proxy geometry, or a simplified copy when the file has none. Display only: you can "
         "move, hide and delete them, not edit their mesh.",
         {{"state", "proxy"}}},
        {"usd.unload", "Unload", "box", "Show the selected USD assets as bounding boxes and free the memory they use.", {{"state", "unloaded"}}},
        {"usd.loadOnly", "Load Only This", "focus-2",
         "Load the selected USD assets in full, and show the stage's other assets as proxies, or boxes where the file has none.",
         {{"state", "full"}, {"only", true}}},
    };
    return all;
}

/** Whether any of ids is in a stage, or a stage itself. */
bool anyInStage(const std::vector<NodeId>& ids)
{
    return std::ranges::any_of(ids, [](NodeId id) { return isStageNode(id) || stageAbove(id) != scene::kNoNode; });
}

bool selectionInStage() { return anyInStage(Graph::current().selection()); }

json pathsOf(const std::vector<NodeId>& ids)
{
    json out = json::array();
    for (NodeId id : ids)
        out.push_back(Graph::current().path(id));
    return out;
}

/** The choices for targets, which need not be selected. The one matching current, if any, is checked. */
void fillStates(QMenu* menu, const std::vector<NodeId>& targets, const std::string& current = {})
{
    menu->setToolTipsVisible(true);
    for (const StateAction& s : stateActions())
    {
        QAction* row = ui::menus::addActionRow(menu, s.id);
        if (!row)
            continue;
        row->setEnabled(true);
        row->disconnect();
        if (!current.empty())
            // As it opens the menu sets each row's tick from its action, which has none.
            QObject::connect(menu, &QMenu::aboutToShow, row, [row, on = s.call["state"] == current] {
                row->setCheckable(true);
                row->setChecked(on);
            });
        QObject::connect(row, &QAction::triggered, menu, [targets, call = s.call] {
            json args = call;
            args["args"] = pathsOf(targets);
            ui::actions::run(json{{"command", "usdLoadState"}, {"args", args}});
        });
    }
}
} // namespace

void registerLoadStates(ext::Context& ctx)
{
    ui::selectionHandlers::add(ctx, {.id = "usd.standInAsset",
                                     .label = "USD asset under its stand-in",
                                     .redirect = [](const ui::selectionHandlers::Hit& h) -> std::optional<std::vector<std::string>> {
                                         const Graph& g = Graph::current();
                                         const scene::Node* n = g.node(h.node);
                                         if (!n || !n->type().isA(kStandInType) || g.parent(h.node) == scene::kNoNode)
                                             return std::nullopt;
                                         return std::vector<std::string>{g.path(g.parent(h.node))};
                                     },
                                     .always = true});
    scene::standIns::add(ctx, {.nodeType = kStandInType, .load = [](const std::vector<std::string>& standIns) {
                                   ops::execute("usdLoadState", {{"args", standIns}, {"state", "full"}});
                               }});

    ui::menus::addItem(ctx, {.id = "usd.menu.loading", .menu = "File", .kind = ui::menus::Kind::Submenu, .label = "USD Loading", .after = "File/file.import"});
    json rows = json::array();
    for (const StateAction& s : stateActions())
    {
        std::string python = "usdLoadState(";
        for (const auto& [flag, value] : s.call.items())
            python += (python.back() == '(' ? "" : ", ") + flag + "=" + (value.is_boolean() ? "True" : "\"" + value.get<std::string>() + "\"");
        ui::actions::add(ctx, {.id = s.id,
                               .label = s.label,
                               .category = "USD",
                               .enabled = selectionInStage,
                               .doc = s.doc,
                               .python = python + ")",
                               .command = "usdLoadState",
                               .call = s.call,
                               .icon = s.icon,
                               .keywords = {"usd", "payload", "proxy", "load", "unload", "stage"}});
        ui::menus::addItem(ctx, {.menu = "File/USD Loading", .action = s.id});
        rows.push_back({{"label", s.label}, {"action", s.id}});
    }
    ui::markingMenus::addItem(ctx, {.menu = "viewportObject",
                                    .slot = "overflow",
                                    .item = {{"label", "USD Loading"}, {"children", {{"overflow", rows}}}},
                                    .shown = selectionInStage});
    ui::outliner::addMenuSection(ctx, [](QMenu* menu, const std::vector<NodeId>& targets) {
        if (!anyInStage(targets))
            return;
        fillStates(menu->addMenu("USD Loading"), targets);
        menu->addSeparator();
    });
    ui::outliner::addLoadMenu(ctx, {.standInType = kStandInType, .fill = fillStates});
}
} // namespace lila::usd
