#include "ui/UnrealSendOptions.h"

#include "core/PrefStore.h"
#include "link/UnrealLink.h"
#include "ui/Controls.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

namespace lila::ui::unrealSendOptions
{
namespace
{
std::string sendKey(const char* name)
{
    return std::string("/send/") + name;
}

QLineEdit* folderField(const char* name, const char* fallback, QWidget* parent)
{
    auto* field = new QLineEdit(QString::fromStdString(PrefStore::get().value<std::string>(link::kUnrealPrefFile, sendKey(name), fallback)), parent);
    field->setPlaceholderText(fallback);
    return field;
}

QCheckBox* checkField(const char* name, bool fallback, QWidget* parent)
{
    auto* box = new QCheckBox(parent);
    box->setChecked(PrefStore::get().value<bool>(link::kUnrealPrefFile, sendKey(name), fallback));
    return box;
}
} // namespace

std::vector<std::pair<QString, std::string>> collisionChoices()
{
    return {{"Import default", ""}, {"None", "none"}, {"Box", "box"}, {"Convex", "convex"}, {"Render mesh", "complexAsSimple"}, {"UCX meshes only", "ucx"}};
}

bool edit(QWidget* parent, int newObjects)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(newObjects > 0 ? "Send to Unreal" : "Send to Unreal Options");
    dialog.setMinimumWidth(440);
    auto* v = new QVBoxLayout(&dialog);
    if (newObjects > 0)
        v->addWidget(new QLabel(newObjects == 1 ? QString("1 object goes to Unreal for the first time.")
                                                : QString("%1 objects go to Unreal for the first time.").arg(newObjects),
                                &dialog));

    auto* form = new QFormLayout;
    form->setLabelAlignment(Qt::AlignRight);
    QLineEdit* folder = folderField("folder", link::kSendFolder, &dialog);
    form->addRow("Static meshes", folder);
    QLineEdit* skeletalFolder = folderField("skeletalFolder", link::kSendSkeletalFolder, &dialog);
    skeletalFolder->setToolTip("Skinned meshes go here, one skeletal mesh per selected object.");
    form->addRow("Skeletal meshes", skeletalFolder);

    enum
    {
        Separate,
        Merged,
    };
    auto* groups = new controls::Segmented(&dialog);
    groups->add("Separate", {}, "A static mesh per mesh in the group, named after it", Separate);
    groups->add("Merged", {}, "The whole group as one static mesh", Merged);
    groups->setCurrent(PrefStore::get().value<bool>(link::kUnrealPrefFile, sendKey("separate"), true) ? Separate : Merged);
    form->addRow("Groups", groups);

    QCheckBox* nanite = checkField("nanite", false, &dialog);
    form->addRow("Nanite", nanite);
    auto* collision = new QComboBox(&dialog);
    const std::string current = PrefStore::get().value<std::string>(link::kUnrealPrefFile, sendKey("collision"), "");
    for (const auto& [label, value] : collisionChoices())
    {
        collision->addItem(label, QString::fromStdString(value));
        if (value == current)
            collision->setCurrentIndex(collision->count() - 1);
    }
    form->addRow("Collision", collision);
    QCheckBox* materials = checkField("importMaterials", true, &dialog);
    materials->setToolTip("Create the materials Unreal doesn't have yet.");
    form->addRow("Import materials", materials);
    v->addLayout(form);

    QCheckBox* ask = checkField("ask", true, &dialog);
    ask->setText("Ask before sending new objects");
    ask->setToolTip("Off sends with these settings. Change them later in the Send to Unreal menu or Preferences > Unreal.");
    v->addWidget(ask);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    if (newObjects > 0)
        buttons->button(QDialogButtonBox::Ok)->setText("Send");
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    v->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted)
        return false;
    PrefStore& prefs = PrefStore::get();
    auto folderValue = [](QLineEdit* f, const char* fallback) {
        const std::string text = f->text().trimmed().toStdString();
        return text.empty() ? std::string(fallback) : text;
    };
    prefs.set(link::kUnrealPrefFile, sendKey("folder"), folderValue(folder, link::kSendFolder));
    prefs.set(link::kUnrealPrefFile, sendKey("skeletalFolder"), folderValue(skeletalFolder, link::kSendSkeletalFolder));
    prefs.set(link::kUnrealPrefFile, sendKey("separate"), groups->current() == Separate);
    prefs.set(link::kUnrealPrefFile, sendKey("nanite"), nanite->isChecked());
    prefs.set(link::kUnrealPrefFile, sendKey("collision"), collision->currentData().toString().toStdString());
    prefs.set(link::kUnrealPrefFile, sendKey("importMaterials"), materials->isChecked());
    prefs.set(link::kUnrealPrefFile, sendKey("ask"), ask->isChecked());
    return true;
}
} // namespace lila::ui::unrealSendOptions
