#include "Isolate.h"

#include "core/Events.h"
#include "extensions/ExtensionManager.h"
#include "python/Python.h"
#include "ui/Actions.h"
#include "ui/IconBars.h"
#include "ui/Layouts.h"
#include "ui/LevelToolkit.h"
#include "ui/Menus.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <fstream>

using namespace lila;
using namespace lila::ui;

namespace
{
bool hasBarItem(const std::string& bar, const std::string& id)
{
    const std::vector<const iconBars::Item*> items = iconBars::itemsIn(bar);
    return std::any_of(items.begin(), items.end(), [&](const iconBars::Item* i) { return i->id == id; });
}

/** The extension a studio pipeline would ship: written in one go so a reload sees the edited file. */
void writeExtension(const std::filesystem::path& dir, const std::string& greeting)
{
    std::filesystem::create_directories(dir / "studiokit");
    std::ofstream(dir / "studiokit" / "helpers.py") << "GREETING = '" << greeting << "'\n";
    std::ofstream(dir / "studiokit" / "__init__.py")
        << "import os\n"
           "from lila import events, extension, ui\n"
           "import studiokit_helpers_alias\n"
           "from . import helpers\n"
           "ready = []\n"
           "def initialize_extension():\n"
           "    ui.add_action('studio.hello', lambda: helpers.GREETING, label='Hello')\n"
           "    extension.register_command('studioCube', lambda name='', size=1.0: name, 'Make a cube.', flags=[('name', str, '', 'Name.'), ('size', float, 1.0, 'Size.')])\n"
           "    ui.add_action('studio.cube', command='studioCube', args={'name': 'studioCube'}, label='Studio Cube')\n"
           "    ui.add_menu('studio.menu', title='Studio')\n"
           "    ui.add_menu_item('studio.menu', action='studio.hello')\n"
           "    ui.add_menu_item('studio.menu', label='Make')\n"
           "    ui.add_menu_item('studio.menu/Make', action='studio.cube')\n"
           "    ui.add_bar_item('topBar', action='studio.hello', icon='folder', id='studio.top', icon_size=20)\n"
           "    ui.add_bar_item('statusBar', actions=['studio.hello', '', 'studio.cube'], icon='tools', id='studio.status')\n"
           "    ui.add_level_section('studio.level', 'Studio', ['studio.hello', {'action': 'studio.cube', 'shelf': 'Cube', 'group': 'Make'}], order=5)\n"
           "    ui.add_layout('Studio Layout', os.path.join(os.path.dirname(__file__), 'layout.json'))\n"
           "    events.when_ready(lambda: ready.append(helpers.GREETING))\n";
    // A module outside the package's name that the package imports from its own folder.
    std::ofstream(dir / "studiokit" / "studiokit_helpers_alias.py") << "VALUE = '" << greeting << "'\n";
    std::ofstream(dir / "studiokit" / "layout.json") << R"({"version": 1, "preset": {"open": ["outliner"], "raise": []}, "menuSet": "Model"})";
}
} // namespace

TEST_CASE("extension UI API from Python: registered at load, kept to the extension, current code on reload" * doctest::skip())
{
    isolate();
    REQUIRE(python::init({"lila_ui_extension_tests"}));
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "lila_ext_ui_api";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    writeExtension(dir, "first");
    // The package folder is how its own top-level modules are found, as a studio's sys.path entry would be.
    REQUIRE(python::run("import sys\nsys.path.insert(0, r'" + (dir / "studiokit").string() + "')").ok);
    extensions::ExtensionManager& em = extensions::ExtensionManager::get();
    em.addSearchPath(dir);
    REQUIRE(em.load("studiokit") == "studiokit");

    const Action* cube = actions::find("studio.cube");
    REQUIRE(cube);
    CHECK(cube->command == "studioCube");
    CHECK(cube->call == json{{"name", "studioCube"}});
    CHECK(*actions::registry().ownerOf("studio.hello") == "studiokit");
    CHECK(menus::itemsIn("studio.menu/Make").size() == 1);
    const levelToolkit::Section* level = levelToolkit::registry().find("studio.level");
    REQUIRE(level);
    CHECK(level->title == "Studio");
    CHECK(level->order == 5);
    REQUIRE(level->items.size() == 2);
    CHECK(level->items[0].action == "studio.hello");
    CHECK(level->items[1].shelf == "Cube");
    CHECK(level->items[1].group == "Make");
    CHECK(*levelToolkit::registry().ownerOf("studio.level") == "studiokit");
    CHECK(hasBarItem(iconBars::kTopBar, "studio.top"));
    CHECK(hasBarItem(iconBars::kStatusBar, "studio.status"));
    CHECK(iconBars::registry().find("studio.top")->iconSize == 20);
    CHECK(layouts::find("Studio Layout"));
    CHECK(python::run("from lila import ui\nassert ui.API_VERSION[0] == 1").ok);

    // when_ready runs once startup completes, and at once for a reload after that.
    CHECK(python::run("import studiokit\nassert studiokit.ready == []").ok);
    events::send({.type = events::Event::StartupComplete});
    mainq::drain();
    CHECK(python::run("import studiokit\nassert studiokit.ready == ['first'], studiokit.ready").ok);

    writeExtension(dir, "second");
    em.reload("studiokit");
    CHECK(python::run("import studiokit, studiokit_helpers_alias\n"
                      "assert studiokit.helpers.GREETING == 'second'\n"
                      "assert studiokit_helpers_alias.VALUE == 'second', studiokit_helpers_alias.VALUE")
              .ok);
    CHECK(hasBarItem(iconBars::kTopBar, "studio.top"));

    em.unload("studiokit");
    CHECK_FALSE(actions::find("studio.hello"));
    CHECK_FALSE(actions::find("studio.cube"));
    CHECK(menus::itemsIn("studio.menu/Make").empty());
    CHECK_FALSE(levelToolkit::registry().contains("studio.level"));
    CHECK_FALSE(hasBarItem(iconBars::kTopBar, "studio.top"));
    CHECK_FALSE(hasBarItem(iconBars::kStatusBar, "studio.status"));
    CHECK_FALSE(layouts::find("Studio Layout"));
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("an action needs a function or a command that exists" * doctest::skip())
{
    isolate();
    REQUIRE(python::init({"lila_ui_extension_tests"}));
    CHECK_FALSE(python::run("from lila import ui\nui.add_action('studio.none')").ok);
    CHECK_FALSE(python::run("from lila import ui\nui.add_action('studio.missing', command='noSuchCommandAnywhere')").ok);
    CHECK_FALSE(actions::find("studio.missing"));
}
