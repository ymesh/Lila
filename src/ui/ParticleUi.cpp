#include "ui/ParticleUi.h"

#include "particles/ParticlePresets.h"
#include "ops/Command.h"
#include "ui/Actions.h"
#include "ui/FlurryToolkit.h"
#include "ui/Menus.h"

#include <map>

namespace lila::ui::particleUi
{
namespace
{
const std::vector<std::string> kWords = {"particles", "particle", "flurry", "vfx", "niagara", "emitter", "simulation", "pops"};

} // namespace

const char* presetIcon(const std::string& preset)
{
    static const std::map<std::string, const char*> icons = {{"tears", "droplet"},  {"sweatFlick", "droplet"}, {"sparks", "sparkles"},
                                                              {"dustKick", "grain"},  {"rain", "cloud-rain"},   {"snow", "cloud-snow"},
                                                              {"confetti", "confetti"}, {"spray", "ripple"}};
    auto it = icons.find(preset);
    return it == icons.end() ? "sparkles" : it->second;
}

void registerUi()
{
    flurryToolkit::registerPanel();
    std::vector<std::string> presetIds;
    for (const particles::Preset& p : particles::presets())
    {
        const std::string id = "particles.create." + p.id;
        actions::add({.id = id,
                      .label = p.label,
                      .category = "Create",
                      .run = [preset = p.id] { ops::execute("particleCreate", {{"preset", preset}}, CallSource::UI); },
                      .doc = p.doc + " Uses the selected mesh as the emitter, and a second selected mesh as the collider.",
                      .python = "particleCreate(preset='" + p.id + "')",
                      .icon = presetIcon(p.id),
                      .keywords = kWords});
        presetIds.push_back(id);
    }
    struct Entry
    {
        const char *id, *label, *doc, *command, *icon;
    };
    const Entry entries[] = {
        {"particles.sendUnreal", "Send to Unreal", "The selected particle simulation as a baked Niagara system that plays it back in sync.",
         "unrealSendParticles", "send"},
        {"particles.exportUsd", "Export USD", "The selected particle simulation as USD points, one time sample per frame.", "particleExportUsd", "file-export"},
        {"particles.exportAlembic", "Export Alembic", "The selected particle simulation as Alembic points, one sample per frame.", "particleExportAlembic",
         "file-export"},
        {"particles.bakeTextures", "Bake Cache Textures", "The selected particle simulation as cache textures and a layout file, for playback in any engine.",
         "particleBakeTextures", "photo"},
    };
    std::vector<std::string> outIds;
    for (const Entry& e : entries)
    {
        actions::add({.id = e.id, .label = e.label, .category = "Create", .doc = e.doc, .command = e.command, .icon = e.icon, .keywords = kWords});
        outIds.push_back(e.id);
    }
    for (const char* parent : {"Create", "Effects"})
    {
        const std::string menu = std::string(parent) + "/Particles";
        menus::addSubmenu(parent, "Particles");
        int gap = 0;
        auto item = [&](const std::string& action) {
            if (action.empty())
                menus::addItem({.id = menu + "/sep" + std::to_string(gap++), .menu = menu, .kind = menus::Kind::Separator});
            else
                menus::addItem({.id = menu + "/" + action, .menu = menu, .action = action});
        };
        item("window.flurryToolkit");
        item("");
        for (const std::string& a : presetIds)
            item(a);
        item("");
        for (const std::string& a : outIds)
            item(a);
    }
}
} // namespace lila::ui::particleUi
