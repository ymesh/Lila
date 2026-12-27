// Importing part of a file: usdFilePrims, the prims flag of usdStageOpen and importUsd, and the Import USD Prims window.

#include "UsdTestUtil.h"

#include "ui/Theme.h"

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QLabel>
#include <QPixmap>
#include <QPushButton>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>

#include <cstdlib>

using namespace lila;
using namespace lila::scene;
using namespace lila::usdtest;

namespace
{
const char* kTri = "int[] faceVertexCounts = [3]\nint[] faceVertexIndices = [0, 1, 2]\npoint3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]\n";

/** Two props sharing nothing, a copy referencing one of them, a mesh bound to a material inside another prop, and nested variants. */
std::string pickStage()
{
    const std::string tri = kTri;
    return "#usda 1.0\n(\n    defaultPrim = \"World\"\n    metersPerUnit = 0.01\n    upAxis = \"Z\"\n)\n"
           "def Xform \"World\"\n{\n"
           "def Xform \"Chair\"\n{\ndef Mesh \"Seat\"\n{\n" + tri + "}\ndef Mesh \"Leg\"\n{\n" + tri + "}\n}\n"
           "def \"Copy\" (\n    prepend references = </World/Chair>\n)\n{\n}\n"
           "def Xform \"Lamp\"\n{\ndef Mesh \"Shade\"\n{\n" + tri + "rel material:binding = </World/Shop/Looks/Red>\n}\n}\n"
           "def Xform \"Shop\"\n{\ndef Mesh \"Counter\"\n{\n" + tri + "}\ndef Scope \"Looks\"\n{\n"
           "def Material \"Red\"\n{\ntoken outputs:surface.connect = </World/Shop/Looks/Red/S.outputs:surface>\n"
           "def Shader \"S\"\n{\nuniform token info:id = \"UsdPreviewSurface\"\ncolor3f inputs:diffuseColor = (1, 0, 0)\ntoken outputs:surface\n}\n}\n}\n}\n"
           "def Xform \"Skull\" (\n    variants = {\n        string style = \"real\"\n    }\n    prepend variantSets = \"style\"\n)\n{\n"
           "variantSet \"style\" = {\n"
           "\"real\" {\ndef Xform \"Real\" (\n    variants = {\n        string detail = \"high\"\n    }\n    prepend variantSets = \"detail\"\n)\n{\n"
           "variantSet \"detail\" = {\n\"high\" {\ndef Mesh \"High\"\n{\n" + tri + "}\n}\n\"low\" {\ndef Mesh \"Low\"\n{\n" + tri + "}\n}\n}\n}\n}\n"
           "\"toon\" {\ndef Mesh \"Toon\"\n{\n" + tri + "}\n}\n}\n}\n"
           "}\n";
}

std::string writeStage(const char* folder)
{
    const fs::path dir = tempDir() / "pick" / folder;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::ofstream(dir / "set.usda", std::ios::binary) << pickStage();
    return (dir / "set.usda").generic_string();
}

const json* primAt(const json& prims, const std::string& path)
{
    for (const json& p : prims)
    {
        if (p["path"] == path)
            return &p;
        if (p.contains("children"))
            if (const json* found = primAt(p["children"], path))
                return found;
    }
    return nullptr;
}

bool there(const char* name) { return graph().find(name) != nullptr; }

QTreeWidgetItem* itemAt(QTreeWidget& tree, const QString& path)
{
    for (QTreeWidgetItemIterator it(&tree); *it; ++it)
        if ((*it)->data(0, Qt::UserRole).toString() == path)
            return *it;
    return nullptr;
}

void ensurePickerApp()
{
    if (QApplication::instance())
        return;
#ifdef _WIN32
    _putenv_s("QT_QPA_PLATFORM", "offscreen");
#else
    setenv("QT_QPA_PLATFORM", "offscreen", 1);
#endif
    static int argc = 1;
    static char name[] = "lila_usd_tests";
    static char* argv[] = {name, nullptr};
    static auto* app = new QApplication(argc, argv);
    ui::applyTheme(*app);
}
} // namespace

TEST_CASE("usd pick: usdFilePrims lists what an import makes, for the variants given")
{
    fresh();
    const std::string file = writeStage("list");
    json r = run("usdFilePrims", {{"args", {file}}});
    CHECK(r["defaultPrim"] == "/World");
    CHECK(primAt(r["prims"], "/World/Chair/Seat"));
    CHECK(primAt(r["prims"], "/World/Copy/Seat"));
    CHECK_FALSE(primAt(r["prims"], "/World/Shop/Looks"));
    CHECK(primAt(r["prims"], "/World/Skull/Real/High"));
    CHECK((*primAt(r["prims"], "/World/Skull"))["variants"][0]["selection"] == "real");

    r = run("usdFilePrims", {{"args", {file}}, {"variants", {{"/World/Skull/Real", {{"detail", "low"}}}}}});
    CHECK(primAt(r["prims"], "/World/Skull/Real/Low"));
    CHECK_FALSE(primAt(r["prims"], "/World/Skull/Real/High"));
    CHECK(graph().roots().empty());
}

TEST_CASE("usd pick: a stage opened with prims keeps to them through a reload and a save")
{
    UpAxisScope axis(math::UpAxis::Z);
    fresh();
    const std::string file = writeStage("stage");
    const std::string stage = run("usdStageOpen", {{"args", {file}}, {"prims", {"/World/Chair/Seat", "/World/Lamp"}}});
    auto picked = [&] {
        CHECK(there("Chair|Seat"));
        CHECK_FALSE(there("Chair|Leg"));
        CHECK(there("Lamp|Shade"));
        CHECK_FALSE(there("Counter"));
        CHECK_FALSE(there("Copy"));
        CHECK_FALSE(there("Skull"));
    };
    picked();
    // The lamp's material is inside the shop.
    CHECK(materials::find(graph(), "Red"));
    CHECK(listed(run("usdStageInfo", {{"args", {stage}}})["leftOut"], "/World/Skull"));

    run("usdStageReload");
    picked();
    // An edit and a new object are still written, and nothing left out is mentioned in the edit layer.
    graph().setValue({node("Lamp").id(), Transform::kTranslate, -1}, glm::dvec3(1, 2, 3));
    addMesh("Pebble", geo::makeCube({}), node("World").id());
    const std::string scene = (fs::path(file).parent_path() / "scene.lila").generic_string();
    run("saveScene", {{"args", {scene}}});
    const std::string edits = run("usdStageInfo", {{"args", {stage}}, {"edits", true}})["edits"];
    CHECK(has(edits, "Pebble"));
    CHECK(has(edits, "Lamp"));
    CHECK_FALSE(has(edits, "active"));
    CHECK_FALSE(has(edits, "Skull"));

    run("openScene", {{"args", {scene}}, {"force", true}});
    run("usdStageReload");
    picked();
    CHECK(there("Pebble"));
}

TEST_CASE("usd pick: a prim others in the file reference stays active for them")
{
    fresh();
    const std::string file = writeStage("reference");
    run("usdStageOpen", {{"args", {file}}, {"prims", {"/World/Copy"}}});
    CHECK(there("Copy|Seat"));
    CHECK(there("Copy|Leg"));
    CHECK_FALSE(there("Lamp"));
}

TEST_CASE("usd pick: prims and variants together, and paths that don't exist")
{
    fresh();
    const std::string file = writeStage("both");
    json r = run("importUsd", {{"args", {file}}, {"prims", {"/World/Skull", "/World/Nope"}}, {"variants", {{"/World/Skull", {{"style", "toon"}}}}}, {"report", true}});
    CHECK(there("Skull|Toon"));
    CHECK_FALSE(there("Chair"));
    CHECK(listed(r["warnings"], "/World/Nope"));
    fresh();
    CHECK_THROWS(run("importUsd", {{"args", {file}}, {"prims", {"/World/Nope"}}}));
    CHECK_THROWS(run("usdStageOpen", {{"args", {file}}, {"prims", {"/World/Nope"}}}));
    CHECK(graph().roots().empty());
}

TEST_CASE("usd pick: the window imports the checked prims with the picked variants")
{
    ensurePickerApp();
    fresh();
    const std::string file = writeStage("window");
    run("usdPrimPicker", {{"args", {file}}});
    QDialog* window = nullptr;
    for (QWidget* w : QApplication::topLevelWidgets())
        if (w->objectName() == "usdPrimPicker")
            window = qobject_cast<QDialog*>(w);
    REQUIRE(window);
    auto* tree = window->findChild<QTreeWidget*>();
    auto* count = window->findChild<QLabel*>("count");
    REQUIRE(itemAt(*tree, "/World/Chair/Leg"));
    CHECK(count->text() == "14 of 14 prims");

    itemAt(*tree, "/World/Chair/Leg")->setCheckState(0, Qt::Unchecked);
    itemAt(*tree, "/World/Shop")->setCheckState(0, Qt::Unchecked);
    itemAt(*tree, "/World/Copy")->setCheckState(0, Qt::Unchecked);
    CHECK(itemAt(*tree, "/World/Chair")->checkState(0) == Qt::PartiallyChecked);
    QApplication::processEvents();
    CHECK(count->text() == "8 of 14 prims");

    auto pick = [&](const char* set, const char* variant) {
        auto* box = window->findChild<QComboBox*>(set);
        REQUIRE(box);
        box->setCurrentText(variant);
        Q_EMIT box->activated(box->currentIndex());
        QApplication::processEvents();
    };
    pick("detail", "low");
    REQUIRE(itemAt(*tree, "/World/Skull/Real/Low"));
    CHECK(itemAt(*tree, "/World/Skull/Real/Low")->checkState(0) == Qt::Checked);
    CHECK(itemAt(*tree, "/World/Chair/Leg")->checkState(0) == Qt::Unchecked);
    CHECK(itemAt(*tree, "/World/Shop/Counter")->checkState(0) == Qt::Unchecked);
    QApplication::processEvents();
    const fs::path out = tempDir() / "panels" / "picker.png";
    fs::create_directories(out.parent_path());
    CHECK(window->grab().save(QString::fromStdWString(out.wstring()), "PNG"));
    MESSAGE("window grab: " << out.string());

    for (QPushButton* b : window->findChildren<QPushButton*>())
        if (b->text() == "Import")
            b->click();
    CHECK(there("Skull|Real|Low"));
    CHECK(there("Chair|Seat"));
    CHECK_FALSE(there("Chair|Leg"));
    CHECK_FALSE(there("Counter"));
    CHECK_FALSE(there("Copy"));
    QApplication::processEvents();
}
