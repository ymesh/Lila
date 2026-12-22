#include <doctest/doctest.h>

#include "core/PrefStore.h"
#include "ops/Command.h"
#include "scene/Naming.h"
#include "scene/Node.h"
#include "scene/SceneCommands.h"
#include "ui/PreferencesDialog.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>

#include <QFormLayout>
#include <QTabWidget>
#include <QToolButton>

using namespace lila;

TEST_CASE("preference sections collapse their rows and remember it")
{
    const char* key = "/preferences/collapsed/Interface/Floating Shelf";
    PrefStore::get().set("general", key, false);
    auto* dialog = new ui::PreferencesDialog;
    QToolButton* header = nullptr;
    for (QToolButton* b : dialog->findChildren<QToolButton*>())
        if (b->text() == "Floating Shelf")
            header = b;
    REQUIRE(header);
    auto* form = qobject_cast<QFormLayout*>(header->parentWidget()->layout());
    REQUIRE(form);
    int headerRow = -1;
    form->getWidgetPosition(header, &headerRow, nullptr);
    CHECK(form->isRowVisible(headerRow + 1));

    header->click();
    CHECK_FALSE(form->isRowVisible(headerRow + 1));
    CHECK(form->isRowVisible(headerRow));
    CHECK(PrefStore::get().value<bool>("general", key, false));
    delete dialog;

    dialog = new ui::PreferencesDialog;
    for (QToolButton* b : dialog->findChildren<QToolButton*>())
        if (b->text() == "Floating Shelf")
            CHECK_FALSE(b->isChecked());
    PrefStore::get().set("general", key, false);
    delete dialog;
}

TEST_CASE("the Naming page edits the scope it shows")
{
    using scene::naming::Scope;
    if (!ops::find("namingConvention"))
    {
        scene::types::registerBuiltins();
        scene::registerCommands();
    }
    ops::execute("namingConvention", {{"reset", true}, {"scene", true}});
    const nlohmann::json before = scene::naming::settings(Scope::User);
    ui::PreferencesDialog dialog;
    QToolButton *shared = nullptr, *here = nullptr;
    for (QToolButton* b : dialog.findChildren<QToolButton*>())
    {
        shared = b->text() == "All Workspaces" ? b : shared;
        here = b->text() == "This Scene" ? b : here;
    }
    REQUIRE(shared);
    REQUIRE(here);
    auto* page = here->parentWidget()->parentWidget();
    QComboBox* joints = nullptr;
    auto* form = qobject_cast<QFormLayout*>(page->layout());
    REQUIRE(form);
    for (int row = 0; row < form->rowCount(); ++row)
        if (auto* label = form->itemAt(row, QFormLayout::LabelRole); label && label->widget() && label->widget()->property("text") == "Joints")
            joints = qobject_cast<QComboBox*>(form->itemAt(row, QFormLayout::FieldRole)->widget());
    REQUIRE(joints);
    auto* status = dialog.findChild<QLabel*>("namingStatus");
    auto* reset = dialog.findChild<QPushButton*>("namingReset");

    here->click();
    joints->setCurrentIndex(joints->findData("camelCase"));
    CHECK(scene::naming::overrides(Scope::Scene)["rules"]["joint"] == "camelCase");
    CHECK(scene::naming::settings(Scope::User) == before);
    CHECK(status->text() == "Joints");
    CHECK(form->labelForField(joints)->font().bold());

    shared->click();
    CHECK(joints->currentData().toString().toStdString() == before["rules"]["joint"].get<std::string>());
    CHECK_FALSE(form->labelForField(joints)->font().bold());

    here->click();
    reset->click();
    CHECK(scene::naming::overrides(Scope::Scene).empty());
    CHECK(status->text().startsWith("None"));
}

TEST_CASE("searching the preferences leaves the Naming page's refresh working")
{
    if (!ops::find("namingConvention"))
    {
        scene::types::registerBuiltins();
        scene::registerCommands();
    }
    ui::PreferencesDialog dialog;
    dialog.show();
    QLineEdit* search = nullptr;
    for (QLineEdit* e : dialog.findChildren<QLineEdit*>())
        if (e->placeholderText() == "Search preferences")
            search = e;
    REQUIRE(search);
    auto* status = dialog.findChild<QLabel*>("namingStatus");
    REQUIRE(status);
    auto* form = qobject_cast<QFormLayout*>(status->parentWidget()->parentWidget()->layout());
    REQUIRE(form);
    const int rows = form->rowCount();

    // Moves the page's own rows into the results, with the focus in the search as when typing.
    dialog.activateWindow();
    search->setFocus();
    search->setText("settings for");
    QCoreApplication::processEvents();
    CHECK(form->rowCount() < rows);
    // The page refreshes twice a second while its scope row shows.
    QElapsedTimer waited;
    waited.start();
    while (waited.elapsed() < 1200)
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
    search->setText("s");
    waited.restart();
    while (waited.elapsed() < 1200)
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
    search->clear();
    CHECK(form->rowCount() == rows);
}

TEST_CASE("the Interface page follows General and holds the window toggles")
{
    ui::PreferencesDialog dialog;
    auto* tabs = dialog.findChild<QTabWidget*>();
    REQUIRE(tabs);
    REQUIRE(tabs->count() > 1);
    CHECK(tabs->tabText(0) == "General");
    CHECK(tabs->tabText(1) == "Interface");
    CHECK(dialog.width() >= 840);
    bool window = false;
    for (QToolButton* b : tabs->widget(1)->findChildren<QToolButton*>())
        window |= b->text() == "Window";
    CHECK(window);
}
