// Throwaway visual check: builds a scatter group, opens the node editor offscreen and grabs it to a PNG.
#include "ops/Command.h"
#include "core/MainQueue.h"
#include "gn/Gn.h"
#include "io/SceneFile.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "ui/NodeEditor.h"
#include "core/PrefStore.h"
#include "ui/Theme.h"
#include "ui/ThemeModel.h"

#include <QApplication>
#include <QTimer>

#include <cstdlib>
#include <filesystem>

using namespace lila;
using json = nlohmann::json;

int main(int argc, char** argv)
{
    auto dir = std::filesystem::temp_directory_path() / "lila_gn_demo";
    std::filesystem::create_directories(dir);
#ifdef _WIN32
    _putenv_s("LILA_CONFIG_DIR", dir.string().c_str());
#else
    setenv("LILA_CONFIG_DIR", dir.string().c_str(), 1);
#endif
    mainq::init();
    ops::registerBuiltins();
    scene::types::registerBuiltins();
    gn::registerTypes();
    scene::registerCommands();
    io::registerCommands();
    gn::registerCommands();

    QApplication app(argc, argv);
    // Optional second argument: a theme to draw in, such as Colour.
    if (argc > 2)
        ui::themes::setCurrent(argv[2]);
    PrefStore::get().set("general", "/nodeEditor/minimap", true);
    ui::applyTheme(app);

    auto run = [](const char* n, json c) { return ops::execute(n, c); };
    auto a = [](std::initializer_list<json> l) { return json{{"args", json(l)}}; };
    std::string mesh = run("polyPlane", {{"name", "Ground"}})[0];
    run("gnCreateGroup", a({"Scatter"}));
    auto add = [&](const char* t, double x, double y) { return run("gnAddNode", {{"args", {"Scatter", t}}, {"position", {x, y}}}).get<std::string>(); };
    run("gnMoveNodes", {{"args", {"Scatter"}}, {"positions", {{"GroupInput", {-520, 0}}, {"GroupOutput", {520, 0}}}}});
    std::string dist = add("DistributePointsOnFaces", -300, 0), cube = add("MeshCube", -300, 200), iop = add("InstanceOnPoints", 0, 0),
                rnd = add("RandomValue", -300, 360), real = add("RealizeInstances", 260, 0), join = add("JoinGeometry", 400, 120);
    run("gnSetValue", a({"Scatter", rnd + ".dataType", "vector"}));
    run("gnSetValue", a({"Scatter", cube + ".size", json::array({5, 5, 5})}));
    run("gnConnect", a({"Scatter", "GroupInput.geometry", dist + ".mesh"}));
    run("gnConnect", a({"Scatter", dist + ".points", iop + ".points"}));
    run("gnConnect", a({"Scatter", cube + ".mesh", iop + ".instance"}));
    run("gnConnect", a({"Scatter", dist + ".rotation", iop + ".rotation"}));
    run("gnConnect", a({"Scatter", rnd + ".value", iop + ".scale"}));
    run("gnConnect", a({"Scatter", iop + ".instances", real + ".geometry"}));
    run("gnConnect", a({"Scatter", real + ".geometry", join + ".geometry"}));
    run("gnConnect", a({"Scatter", "GroupInput.geometry", join + ".geometry"}));
    run("gnConnect", a({"Scatter", join + ".geometry", "GroupOutput.geometry"}));
    run("gnExposeInput", a({"Scatter", dist + ".density", "density"}));
    run("gnApply", a({mesh, "Scatter"}));
    json into = json::array({json::array({dist, "points", iop, "points"}), json::array({cube, "mesh", iop, "instance"}),
                             json::array({dist, "rotation", iop, "rotation"}), json::array({rnd, "value", iop, "scale"})});
    run("gnSetTies", a({"Scatter", json::array({{{"links", into}, {"position", {-65, 130}}, {"angle", 0}, {"color", "teal"}}})}));
    run("gnSetFrames", a({"Scatter", json::array({{{"label", "Scatter points"}, {"position", {-320, -40}}, {"size", {520, 560}}, {"color", "blue"},
                                                  {"nodes", {dist, cube, rnd, iop}}}})}));
    // A reroute on the realize wire, and a portal carrying the input geometry to the join.
    std::string reroute = add("Reroute", 330, 260);
    run("gnConnect", a({"Scatter", real + ".geometry", reroute + ".input"}));
    run("gnConnect", a({"Scatter", reroute + ".output", join + ".geometry"}));
    run("gnDisconnect", {{"args", {"Scatter", join + ".geometry"}}, {"source", real + ".geometry"}});
    std::string send = add("PortalSend", -300, 560), receive = add("PortalReceive", 200, 400), lost = add("PortalReceive", 200, 520);
    run("gnSetValue", a({"Scatter", send + ".name", "ground"}));
    run("gnSetValue", a({"Scatter", receive + ".name", "ground"}));
    run("gnSetValue", a({"Scatter", lost + ".name", "missing"}));
    run("gnConnect", a({"Scatter", "GroupInput.geometry", send + ".value"}));
    run("gnConnect", a({"Scatter", receive + ".value", join + ".geometry"}));
    run("gnDisconnect", {{"args", {"Scatter", join + ".geometry"}}, {"source", "GroupInput.geometry"}});
    run("gnSetNodeFlags", {{"args", {"Scatter", cube}}, {"collapsed", true}});
    run("gnSetNodeFlags", {{"args", {"Scatter", dist}}, {"hideUnused", true}});
    run("gnSetNodeFlags", {{"args", {"Scatter", real}}, {"muted", true}});

    ui::NodeEditor editor;
    editor.resize(1400, 640);
    editor.setGroup("Scatter");
    editor.show();
    std::string out = argc > 1 ? argv[1] : (dir / "node_editor.png").string();
    QTimer::singleShot(300, [&] {
        editor.frameAll();
        QTimer::singleShot(200, [&] {
            editor.grab().save(QString::fromStdString(out));
            app.quit();
        });
    });
    return app.exec();
}
