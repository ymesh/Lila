#include "ui/MaterialEditor.h"

#include "ops/Command.h"
#include "ops/Undo.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/PrefStore.h"
#include "core/ProjectTextures.h"
#include "core/Profile.h"
#include "geo/Mesh.h"
#include "scene/Components.h"
#include "scene/Graph.h"
#include "scene/MaterialInstances.h"
#include "scene/Materials.h"
#include "scene/MeshNodes.h"
#include "ui/AchievementRules.h"
#include "ui/Actions.h"
#include "ui/AttributeEditor.h"
#include "ui/ChoiceTips.h"
#include "ui/ColorPopup.h"
#include "ui/Controls.h"
#include "ui/LocateFlash.h"
#include "ui/Menus.h"
#include "ui/Deletion.h"
#include "ui/DockSidebar.h"
#include "ui/GripSplitter.h"
#include "ui/Icons.h"
#include "ui/ImagePicker.h"
#include "ui/MaterialDraw.h"
#include "ui/MaterialThumbnails.h"
#include "ui/OutlinerFilter.h"
#include "ui/SpinScrub.h"
#include "tex/TextureSet.h"
#include "ui/TextureCache.h"
#include "ui/TextureGraphUi.h"
#include "ui/TexturePicker.h"
#include "ui/UiCommands.h"
#include "ui/UiCommon.h"
#include "ui/ValueReset.h"

#include <QGuiApplication>
#include <QApplication>
#include <QAbstractItemView>
#include <QCheckBox>
#include <QDoubleValidator>
#include <QDropEvent>
#include <QFileInfo>
#include <QMimeData>
#include <QMouseEvent>
#include <QComboBox>
#include <QDockWidget>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHelpEvent>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QContextMenuEvent>
#include <QMenu>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QSpinBox>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QWheelEvent>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>

#include <cmath>
#include <optional>
#include <set>

namespace lila::ui
{
namespace
{
using namespace scene::material;
namespace fs = std::filesystem;

constexpr int kPreviewThumb = 40;
/** A map picker row value that takes the map from the texture set named after it. */
constexpr const char* kSetValuePrefix = "texset:";

void dimLabel(QLabel* l) { l->setStyleSheet("color: #8a8a8a;"); }
constexpr const char* kPreviewSizePref = "/materialEditor/previewSize";
constexpr const char* kPreviewShapePref = "/materialEditor/previewShape";
/** Height of the list and preview above the attributes, once dragged. */
constexpr const char* kListHeightPref = "/materialEditor/listHeight";
constexpr int kPreviewDefault = 160, kPreviewMin = 96, kPreviewMax = 512;
/** The preview shape that draws on the first selected mesh. */
constexpr const char* kSelectedShape = "selected";

int previewSize() { return std::clamp(PrefStore::get().value<int>("general", kPreviewSizePref, kPreviewDefault), kPreviewMin, kPreviewMax); }

/** The material preview: right-click picks the shape and size, Ctrl+wheel resizes. */
class PreviewLabel : public QLabel
{
public:
    PreviewLabel(QWidget* parent, std::function<void()> changed) : QLabel(parent), mChanged(std::move(changed))
    {
        setObjectName("materialPreview");
        setAlignment(Qt::AlignCenter);
        setToolTip("<b>Preview</b><br>Right-click for the shape and size. Ctrl+scroll to resize.");
        applySize();
    }

    void applySize() { setFixedSize(previewSize(), previewSize()); }

protected:
    void contextMenuEvent(QContextMenuEvent* e) override
    {
        QMenu menu(this);
        QMenu* shapes = menu.addMenu("Shape");
        const std::string shape = PrefStore::get().value<std::string>("general", kPreviewShapePref, "ball");
        const std::vector<std::pair<const char*, std::string>> choices{{"Ball", "ball"},         {"Sphere", "sphere"},
                                                                       {"Cube", "cube"},         {"Plane", "plane"},
                                                                       {"Cylinder", "cylinder"}, {"Selected Mesh", kSelectedShape}};
        for (const auto& [label, id] : choices)
        {
            QAction* a = shapes->addAction(label);
            a->setCheckable(true);
            a->setChecked(shape == id);
            connect(a, &QAction::triggered, this, [this, id] { set(kPreviewShapePref, id); });
        }
        QMenu* sizes = menu.addMenu("Size");
        for (auto [label, px] : {std::pair{"Small", 128}, {"Medium", 192}, {"Large", 256}, {"Extra Large", 384}})
        {
            QAction* a = sizes->addAction(label);
            a->setCheckable(true);
            a->setChecked(previewSize() == px);
            connect(a, &QAction::triggered, this, [this, px] { set(kPreviewSizePref, px); });
        }
        menu.exec(e->globalPos());
    }

    void wheelEvent(QWheelEvent* e) override
    {
        if (!(e->modifiers() & Qt::ControlModifier))
            return QLabel::wheelEvent(e);
        mWheel += e->angleDelta().y();
        if (const int notches = mWheel / 120; notches != 0)
        {
            mWheel -= notches * 120;
            set(kPreviewSizePref, std::clamp(previewSize() + notches * 32, kPreviewMin, kPreviewMax));
        }
        e->accept();
    }

private:
    void set(const char* key, const nlohmann::json& value)
    {
        PrefStore::get().set("general", key, value);
        applySize();
        mChanged();
    }

    std::function<void()> mChanged;
    int mWheel = 0;
};

QColor displayColor(const glm::dvec3& linear)
{
    return QColor::fromRgbF(linearToSrgb(float(linear.x)), linearToSrgb(float(linear.y)), linearToSrgb(float(linear.z)));
}

/** assignMaterial with no objects would find something to assign to: faces in face mode, else selected meshes. */
bool hasAssignTargets()
{
    scene::Graph& g = scene::Graph::current();
    if (scene::components::mode() == scene::ComponentMode::Face)
        for (const auto& [node, ids] : scene::components::selected(scene::ComponentMode::Face))
            if (!ids.empty())
                return true;
    auto isMesh = [&](scene::NodeId id) {
        const scene::Node* n = g.node(id);
        return n && n->type().isA("mesh");
    };
    for (scene::NodeId id : g.selection())
        if (isMesh(id) || std::ranges::any_of(g.descendants(id), isMesh))
            return true;
    return false;
}

/** Creates a material and, when there is something to assign it to (or `always`), assigns it, as one undo step. */
json createAndAssign(bool always)
{
    UndoChunk chunk("New Material");
    json name = runUi("createMaterial", {{"args", json::array({"M_Material"})}});
    if (name.is_string() && (always || hasAssignTargets()))
        runUi("assignMaterial", {{"args", json::array({name})}});
    return name;
}

/** The local image files among dropped urls (Explorer, Lila's file dialog). */
std::vector<std::string> droppedImages(const QMimeData* mime)
{
    std::vector<std::string> files;
    if (!mime || !mime->hasUrls())
        return files;
    for (const QUrl& url : mime->urls())
    {
        if (!url.isLocalFile())
            continue;
        QFileInfo file(url.toLocalFile());
        if (file.isFile() && projectTextures::isImageExtension(file.suffix().toStdString()))
            files.push_back(file.absoluteFilePath().toStdString());
    }
    return files;
}

/** Sets each file on the channel its name suggests, as one undo step. Of two files for one channel the shorter name wins. */
void assignByName(const scene::Node& material, std::vector<std::string> files)
{
    std::ranges::sort(files, [](const std::string& a, const std::string& b) {
        return a.size() != b.size() ? a.size() < b.size() : a < b;
    });
    UndoChunk chunk("Assign Textures");
    std::set<std::string> filled;
    std::string skipped;
    for (const std::string& file : files)
    {
        std::string channel = scene::materials::guessTextureChannel(file);
        std::string key = channel == "mro" ? "orm" : channel;
        if (channel.empty() || !filled.insert(key).second)
        {
            if (!skipped.empty())
                skipped += ", ";
            skipped += paths::toUtf8(paths::fromUtf8(file).filename());
            continue;
        }
        runUi("setMaterialTexture", {{"args", json::array({material.path()})}, {"channel", channel}, {"path", file}});
    }
    if (!skipped.empty())
        log::warn("Textures not assigned (no channel in the name, or the channel was already taken): {}", skipped);
    achievementRules::texturesDropped(int(filled.size()));
}

/** Accepts image files dropped on a texture slot or the editor and hands their paths to `drop`. */
class TextureDrop : public QObject
{
public:
    TextureDrop(QObject* parent, std::function<void(const std::vector<std::string>&)> drop)
        : QObject(parent), mDrop(std::move(drop))
    {
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        switch (event->type())
        {
        case QEvent::DragEnter:
        case QEvent::DragMove:
        {
            auto* e = static_cast<QDropEvent*>(event);
            if (droppedImages(e->mimeData()).empty())
                return QObject::eventFilter(watched, event);
            e->acceptProposedAction();
            return true;
        }
        case QEvent::Drop:
        {
            auto* e = static_cast<QDropEvent*>(event);
            std::vector<std::string> files = droppedImages(e->mimeData());
            if (files.empty())
                return QObject::eventFilter(watched, event);
            e->acceptProposedAction();
            mDrop(files);
            return true;
        }
        default:
            return QObject::eventFilter(watched, event);
        }
    }

private:
    std::function<void(const std::vector<std::string>&)> mDrop;
};

QIcon swatchIcon(const QColor& c)
{
    QPixmap pm(36, 18);
    pm.fill(c);
    QPainter p(&pm);
    p.setPen(QColor(20, 20, 20));
    p.drawRect(pm.rect().adjusted(0, 0, -1, -1));
    return QIcon(pm);
}

constexpr const char* kHideReferenced = "/materialEditor/hideReferenced";
constexpr const char* kHideUnused = "/materialEditor/hideUnused";
constexpr const char* kSelectionOnly = "/materialEditor/selectionOnly";
// Bit masks of the shading models and blend modes shown; 0 shows all.
constexpr const char* kModelFilter = "/materialEditor/shadingModels";
constexpr const char* kBlendFilter = "/materialEditor/blendModes";

const QStringList& shadingModelLabels()
{
    static const QStringList labels{"Default Lit", "Painterly", "Toon", "Foliage", "Unlit", "Skin", "Cloth", "Clearcoat", "Hair", "Eye", "Volume"};
    return labels;
}

const QStringList& blendModeLabels()
{
    static const QStringList labels{"Opaque", "Masked", "Translucent"};
    return labels;
}

bool isDefaultRow(const QListWidgetItem* item)
{
    return item && item->data(Qt::UserRole).toBool();
}

bool hasTextureMaps(const scene::Node& material)
{
    for (const auto& channel : scene::materials::textureChannels())
        if (!material.as<std::string>(channel.second).empty())
            return true;
    return false;
}

/** The texture sets drawing a material's maps in the viewport: per map slot, the set that supplies it there. */
struct BoundSet
{
    std::map<int, std::string> from;
};

/** Whether a set has what the viewport draws in one of the material's map slots. */
bool setSupplies(const tex::SetSettings& s, int attr)
{
    switch (attr)
    {
    case kBaseColorMap: return s.channel("baseColor") != nullptr;
    case kNormalMap: return s.channel("normal") != nullptr;
    case kEmissiveMap: return s.channel("emissive") != nullptr;
    case kAmbientOcclusionMap: return s.channel("ao") != nullptr;
    case kRoughnessMap: return s.channel("roughness") != nullptr;
    case kMetallicMap: return s.channel("metallic") != nullptr;
    case kOrmMap: return s.channel("ao") || s.channel("roughness") || s.channel("metallic");
    default: return false;
    }
}

BoundSet boundSet(const scene::Node& material)
{
    scene::Graph& g = scene::Graph::current();
    BoundSet out;
    if (!PrefStore::get().value<bool>("general", "/texture/liveViewport", true))
        return out;
    for (const auto& [channel, attr] : scene::materials::textureChannels())
    {
        const std::string name = scene::materials::textureSetFor(material, channel);
        scene::Node* set = name.empty() ? nullptr : tex::findSet(g, name);
        if (!set)
            continue;
        try
        {
            if (setSupplies(tex::readSettings(*set), attr))
                out.from[attr] = name;
        }
        catch (const std::exception&)
        {
        }
    }
    return out;
}

/** A material map picker's rows for taking the map from a texture set: "texset:<set>" values. */
std::vector<texturePicker::Item> setItems()
{
    std::vector<texturePicker::Item> out;
    for (const std::string& name : tex::setNames(scene::Graph::current()))
        out.push_back({kSetValuePrefix + name, qs(name), {}, "Texture Sets"});
    return out;
}

/** The selected rows' materials, in list order; the default row has none. */
std::vector<scene::Node*> selectedMaterials(const QListWidget* list)
{
    std::vector<scene::Node*> out;
    for (int i = 0; i < list->count(); ++i)
        if (QListWidgetItem* item = list->item(i); item->isSelected() && !isDefaultRow(item))
            if (scene::Node* n = scene::materials::find(scene::Graph::current(), item->text().toStdString()))
                out.push_back(n);
    return out;
}

json materialPaths(const std::vector<scene::Node*>& materials)
{
    json out = json::array();
    for (const scene::Node* n : materials)
        out.push_back(n->path());
    return out;
}

/** The materials the meshes use, faces on a slot with no material counted under the default slot. */
std::set<std::string> usedMaterials(scene::Graph& g, const std::vector<scene::NodeId>& meshes)
{
    std::set<std::string> out;
    for (scene::NodeId id : meshes)
    {
        scene::Node* n = g.node(id);
        if (!n || !n->type().isA("mesh"))
            continue;
        if (const scene::MeshPtr& mesh = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh))
            for (const auto& [slot, faces] : scene::materials::slotUsage(*mesh))
                out.insert(scene::materials::find(g, slot) ? slot : std::string(scene::materials::kDefaultSlot));
    }
    return out;
}

/** The materials on the selected objects. */
std::vector<scene::Node*> materialsOnSelection()
{
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    std::vector<scene::Node*> out;
    for (const std::string& name : usedMaterials(g, {g.selection().begin(), g.selection().end()}))
        if (scene::Node* n = scene::materials::find(g, name); n && n->type().isA("material"))
            out.push_back(n);
    return out;
}

/**
 * Middle-drag moves a list row, from firstRow() down only; dropped(order) then gets the rows' UserRole (or text)
 * in their new order, from firstRow() on.
 */
class MiddleDragReorder : public QObject
{
public:
    MiddleDragReorder(QListWidget* list, std::function<int()> firstRow, std::function<void(const std::vector<std::string>&)> dropped)
        : QObject(list), mList(list), mFirstRow(std::move(firstRow)), mDropped(std::move(dropped))
    {
        list->viewport()->installEventFilter(this);
    }

    bool dragging() const { return mRow >= 0; }

    static std::string key(const QListWidgetItem* item)
    {
        const QVariant v = item->data(Qt::UserRole);
        return (v.typeId() == QMetaType::QString ? v.toString() : item->text()).toStdString();
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        auto* e = dynamic_cast<QMouseEvent*>(event);
        if (!e)
            return QObject::eventFilter(watched, event);
        if (event->type() == QEvent::MouseButtonPress && e->button() == Qt::MiddleButton)
        {
            if (QListWidgetItem* item = mList->itemAt(e->position().toPoint()); item && mList->row(item) >= mFirstRow())
            {
                mRow = mList->row(item);
                mList->viewport()->setCursor(Qt::ClosedHandCursor);
            }
            return true;
        }
        if (mRow < 0)
            return QObject::eventFilter(watched, event);
        if (event->type() == QEvent::MouseMove)
        {
            QListWidgetItem* over = mList->itemAt(QPoint(4, int(e->position().y())));
            int to = over ? mList->row(over) : (e->position().y() < 0 ? mFirstRow() : mList->count() - 1);
            to = std::max(to, mFirstRow());
            if (to != mRow)
            {
                QSignalBlocker block(mList);
                QListWidgetItem* moved = mList->takeItem(mRow);
                mList->insertItem(to, moved);
                mList->setCurrentItem(moved);
                mRow = to;
            }
            return true;
        }
        if (event->type() == QEvent::MouseButtonRelease && e->button() == Qt::MiddleButton)
        {
            mRow = -1;
            mList->viewport()->unsetCursor();
            std::vector<std::string> order;
            for (int i = mFirstRow(); i < mList->count(); ++i)
                order.push_back(key(mList->item(i)));
            mDropped(order);
            return true;
        }
        return QObject::eventFilter(watched, event);
    }

private:
    QListWidget* mList;
    std::function<int()> mFirstRow;
    int mRow = -1;
    std::function<void(const std::vector<std::string>&)> mDropped;
};

/** The UserRole + 1 depth of a row: how many parents its material has. */
constexpr int kDepthRole = Qt::UserRole + 1;

/** Indents the rows of material instances under their parent, with the corner arrow nested lists use. */
class InstanceRowDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const int depth = index.data(kDepthRole).toInt();
        if (depth <= 0)
        {
            QStyledItemDelegate::paint(p, option, index);
            return;
        }
        // The row's whole width keeps the selection fill; only its text moves in.
        QStyleOptionViewItem row = option;
        initStyleOption(&row, index);
        const QString text = std::exchange(row.text, QString());
        QStyle* style = row.widget ? row.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &row, p, row.widget);
        const QRect inner = option.rect.adjusted(indent(depth), 0, 0, 0);
        const QRect arrow(inner.left() - kArrow - 2, inner.center().y() - kArrow / 2, kArrow, kArrow);
        icon("corner-down-right").paint(p, arrow);
        const QPalette::ColorRole role = option.state & QStyle::State_Selected ? QPalette::HighlightedText : QPalette::Text;
        style->drawItemText(p, inner.adjusted(2, 0, -2, 0), Qt::AlignVCenter | Qt::AlignLeft, row.palette, true,
                            row.fontMetrics.elidedText(text, Qt::ElideMiddle, inner.width() - 4), role);
    }

    void updateEditorGeometry(QWidget* editor, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyleOptionViewItem row = option;
        row.rect.adjust(indent(index.data(kDepthRole).toInt()), 0, 0, 0);
        QStyledItemDelegate::updateEditorGeometry(editor, row, index);
    }

    /** Room for the indent too, so scrolling sideways reaches the end of a name. */
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        return QStyledItemDelegate::sizeHint(option, index) + QSize(indent(index.data(kDepthRole).toInt()), 0);
    }

    bool helpEvent(QHelpEvent* e, QAbstractItemView* view, const QStyleOptionViewItem& option, const QModelIndex& index) override
    {
        if (e->type() != QEvent::ToolTip || !index.isValid() || index.data(Qt::ToolTipRole).isValid())
            return QStyledItemDelegate::helpEvent(e, view, option, index);
        // The name can be wider than the list.
        QToolTip::showText(e->globalPos(), QString("<b>%1</b><br>Middle-drag to move it in the list.").arg(index.data().toString().toHtmlEscaped()), view,
                           option.rect);
        return true;
    }

private:
    static constexpr int kArrow = 12;
    static int indent(int depth) { return depth > 0 ? 4 + depth * 14 : 0; }
};

/** The materials in list order, each instance after its parent, with its depth. */
std::vector<std::pair<scene::Node*, int>> materialTree(scene::Graph& g)
{
    const std::vector<scene::Node*> all = scene::materials::ordered(g);
    std::vector<std::pair<scene::Node*, int>> out;
    std::function<void(scene::Node*, int)> add = [&](scene::Node* n, int depth) {
        out.emplace_back(n, depth);
        for (scene::Node* child : all)
            if (scene::materials::parentOf(g, *child) == n)
                add(child, depth + 1);
    };
    for (scene::Node* n : all)
        if (!scene::materials::parentOf(g, *n))
            add(n, 0);
    return out;
}

/** New instances of the materials, one undo step. Returns their names. */
json createInstances(const json& parents)
{
    UndoChunk chunk("Create Material Instance");
    json made = json::array();
    for (const json& parent : parents)
        if (json name = runUi("createMaterialInstance", {{"args", json::array({parent})}}); name.is_string())
            made.push_back(name);
    return made;
}

/** The selected objects' materials (the selected faces' in face mode) get an instance each, in their place. */
std::string instanceOnSelection()
{
    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    const bool faceMode = scene::components::mode() == scene::ComponentMode::Face;
    std::map<std::string, std::vector<std::pair<std::string, std::vector<uint32_t>>>> uses;
    for (scene::NodeId id : g.selection())
    {
        const scene::Node* n = g.node(id);
        const scene::MeshPtr mesh = n && n->type().isA("mesh") ? n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh) : nullptr;
        if (!mesh)
            continue;
        std::set<uint32_t> picked;
        if (faceMode)
            for (uint32_t f : scene::components::selected(id, scene::ComponentMode::Face))
                picked.insert(f);
        const std::span<const int32_t> ids = mesh->faceAttrs().get<int32_t>(geo::attr::kMaterial);
        std::map<std::string, std::vector<uint32_t>> faces;
        for (geo::Index f = 0; f < mesh->faceCapacity(); ++f)
            if (mesh->faceValid(f) && (picked.empty() || picked.contains(uint32_t(f))))
                faces[scene::materials::slotName(*mesh, ids.empty() ? 0 : ids[f])].push_back(uint32_t(f));
        for (auto& [slot, list] : faces)
            if (scene::materials::find(g, slot))
                uses[slot].emplace_back(n->path(), std::move(list));
    }
    std::string last;
    UndoChunk chunk("Create Material Instance");
    for (const auto& [slot, objects] : uses)
    {
        const json name = runUi("createMaterialInstance", {{"args", json::array({slot})}});
        if (!name.is_string())
            continue;
        last = name.get<std::string>();
        for (const auto& [object, faces] : objects)
            runUi("assignMaterial", {{"args", json::array({name, object})}, {"faces", faces}});
    }
    return last;
}

QPointer<MaterialEditor>& floatingEditor()
{
    static QPointer<MaterialEditor> e;
    return e;
}

MaterialEditor* showEditor()
{
    if (QDockWidget* d = findDock(kMaterialEditorDock))
    {
        revealDock(d);
        return qobject_cast<MaterialEditor*>(d->widget());
    }
    auto& e = floatingEditor();
    if (!e)
    {
        e = new MaterialEditor(QApplication::activeWindow());
        e->setWindowFlag(Qt::Tool);
        e->setWindowTitle("Material Editor");
        e->setAttribute(Qt::WA_DeleteOnClose);
        e->resize(475, 720);
    }
    e->show();
    e->raise();
    flashLocate(e);
    return e;
}
} // namespace

MaterialEditor::MaterialEditor(QWidget* parent) : QWidget(parent)
{
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(4, 4, 4, 4);

    auto* split = new GripSplitter(this);
    split->setObjectName("materialEditorSplit");
    split->setChildrenCollapsible(false);
    root->addWidget(split);
    auto* topPane = new QWidget(split);
    topPane->setObjectName("materialEditorTop");
    auto* top = new QHBoxLayout(topPane);
    top->setContentsMargins(0, 0, 0, 4);
    auto* listColumn = new QVBoxLayout;
    mFilter = new QLineEdit(this);
    mFilter->setPlaceholderText("Filter");
    mFilter->setClearButtonEnabled(true);
    mFilter->setToolTip("Space or comma separated names. Any may match. * ? [a-z] match the whole name, other terms any part of it.");
    auto* filterRow = new QHBoxLayout;
    filterRow->addWidget(mFilter, 1);
    mFilterMenu = new QToolButton(this);
    mFilterMenu->setIcon(icon("filter"));
    mFilterMenu->setAutoRaise(true);
    mFilterMenu->setCheckable(true);
    mFilterMenu->setPopupMode(QToolButton::InstantPopup);
    mFilterMenu->setToolTip("Filters: shading model, blend mode, referenced, unused, or only those on the selected objects.");
    auto* filterMenu = new QMenu(mFilterMenu);
    auto syncFilterButton = [this] {
        PrefStore& p = PrefStore::get();
        mFilterMenu->setChecked(p.value<bool>("general", kHideReferenced, false) || p.value<bool>("general", kHideUnused, false) ||
                                p.value<bool>("general", kSelectionOnly, false) || p.value<int64_t>("general", kModelFilter, 0) ||
                                p.value<int64_t>("general", kBlendFilter, 0));
    };
    // Each entry toggles one bit; with none checked every type shows.
    auto maskMenu = [&](const char* title, const char* key, const QStringList& labels) {
        QMenu* sub = filterMenu->addMenu(title);
        const int64_t mask = PrefStore::get().value<int64_t>("general", key, 0);
        for (int i = 0; i < labels.size(); ++i)
        {
            QAction* a = sub->addAction(labels[i]);
            a->setCheckable(true);
            a->setChecked(mask & (int64_t(1) << i));
            connect(a, &QAction::toggled, this, [this, key, i, syncFilterButton](bool on) {
                PrefStore& p = PrefStore::get();
                const int64_t bit = int64_t(1) << i, m = p.value<int64_t>("general", key, 0);
                p.set("general", key, on ? m | bit : m & ~bit);
                syncFilterButton();
                applyFilter();
            });
        }
    };
    maskMenu("Shading Model", kModelFilter, shadingModelLabels());
    maskMenu("Blend Mode", kBlendFilter, blendModeLabels());
    filterMenu->addSeparator();
    for (auto [label, key] : {std::pair{"Hide Referenced", kHideReferenced}, {"Hide Unused", kHideUnused}, {"Selection Only", kSelectionOnly}})
    {
        QAction* a = filterMenu->addAction(label);
        a->setCheckable(true);
        a->setChecked(PrefStore::get().value<bool>("general", key, false));
        connect(a, &QAction::toggled, this, [this, key, syncFilterButton](bool on) {
            PrefStore::get().set("general", key, on);
            syncFilterButton();
            applyFilter();
        });
    }
    mFilterMenu->setMenu(filterMenu);
    // A click opens the menu; the checked look only says whether any filter is on.
    connect(filterMenu, &QMenu::aboutToHide, this, syncFilterButton);
    syncFilterButton();
    filterRow->addWidget(mFilterMenu);
    listColumn->addLayout(filterRow);
    mList = new QListWidget(this);
    mList->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    mList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    mList->setItemDelegate(new InstanceRowDelegate(mList));
    new MiddleDragReorder(
        mList, [this] { return mList->count() && isDefaultRow(mList->item(0)) ? 1 : 0; },
        [](const std::vector<std::string>& order) {
            if (!order.empty())
                runUi("reorderMaterials", {{"args", order}});
        });
    listColumn->addWidget(mList, 1);
    top->addLayout(listColumn, 1);
    connect(mFilter, &QLineEdit::textChanged, this, [this] { applyFilter(); });
    auto* buttons = new QVBoxLayout;
    auto iconButton = [this](const char* iconName, const QString& tip) {
        auto* b = new QPushButton(icon(iconName), QString(), this);
        b->setToolTip(tip);
        return b;
    };
    mAssign = iconButton("brush", "Assign: to the selected objects, or the selected faces in face mode.");
    auto* add = iconButton("plus", "New: create a material. With objects or faces selected, also assign it to them.");
    auto* instance = mInstance = iconButton("copy-plus", "Create Material Instance: a material that follows this one in every input you don't override.");
    instance->setObjectName("materialCreateInstance");
    auto* del = mDelete = iconButton("trash", "Delete: the material.");
    auto* showAssigned = iconButton("target", "Show Assigned: the material assigned to the selected object.");
    auto* selectUsers = mSelectUsers =
        iconButton("pointer", "Select Users: what this material is assigned to, whole objects or just the faces where it covers part of a mesh.");
    for (QPushButton* b : {mAssign, add, instance, del, showAssigned, selectUsers})
        buttons->addWidget(b);
    buttons->addStretch();
    top->addLayout(buttons);
    mPreview = new PreviewLabel(this, [this] { requestPreview(); });
    top->addWidget(mPreview, 0, Qt::AlignTop);
    mPreviewTimer = new QTimer(this);
    mPreviewTimer->setSingleShot(true);
    mPreviewTimer->setInterval(60);
    connect(mPreviewTimer, &QTimer::timeout, this, &MaterialEditor::renderPreview);
    // Maps arriving and edits made elsewhere change what the viewport draws; the preview follows.
    auto* epochPoll = new QTimer(this);
    epochPoll->setInterval(400);
    connect(epochPoll, &QTimer::timeout, this, [this] {
        if (isVisible() && materialsEpoch() != mPreviewEpoch)
            requestPreview();
    });
    epochPoll->start();

    auto* scroll = mScroll = new QScrollArea(split);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    mBody = new QWidget;
    mBodyLayout = new QVBoxLayout(mBody);
    mBodyLayout->setContentsMargins(0, 4, 0, 0);
    scroll->setWidget(mBody);
    // Resizing the panel resizes the attributes; the list keeps its height.
    split->setStretchFactor(0, 0);
    split->setStretchFactor(1, 1);
    if (const int height = PrefStore::get().value<int>("general", kListHeightPref, 0); height > 0)
        split->setSizes({height, 1});
    connect(split, &QSplitter::splitterMoved, this, [split] { PrefStore::get().set("general", kListHeightPref, split->sizes().value(0)); });
    auto dropByName = [this](const std::vector<std::string>& files) {
        if (scene::Node* m = current())
            assignByName(*m, files);
    };
    for (QWidget* w : {static_cast<QWidget*>(mPreview), mBody})
    {
        w->setAcceptDrops(true);
        w->installEventFilter(new TextureDrop(w, dropByName));
    }

    connect(add, &QPushButton::clicked, this, [this] {
        json name = createAndAssign(false);
        if (name.is_string())
            showMaterial(name.get<std::string>());
    });
    auto deleteMaterial = [this] {
        json paths = materialPaths(selectedMaterials(mList));
        if (paths.empty())
            if (scene::Node* n = current())
                paths.push_back(n->path());
        if (!paths.empty())
            runUi("delete", {{"args", paths}});
    };
    connect(del, &QPushButton::clicked, this, deleteMaterial);
    connect(instance, &QPushButton::clicked, this, [this] {
        if (scene::Node* n = current())
            if (const json made = createInstances(json::array({n->path()})); !made.empty())
                showMaterial(made.back().get<std::string>());
    });
    deletion::claim(mList, deleteMaterial);
    connect(mAssign, &QPushButton::clicked, this, [this] {
        if (std::string name = currentName(); !name.empty())
            runUi("assignMaterial", {{"args", json::array({name})}});
    });
    connect(showAssigned, &QPushButton::clicked, this, [this] { followSelection(); });
    connect(selectUsers, &QPushButton::clicked, this, [this] {
        if (std::string name = currentName(); !name.empty())
            runUi("selectByMaterial", {{"args", json::array({name})}});
    });
    mList->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(mList, &QListWidget::customContextMenuRequested, this, [this, deleteMaterial](const QPoint& at) {
        QListWidgetItem* item = mList->itemAt(at);
        if (!item)
            return;
        if (!item->isSelected())
            mList->setCurrentItem(item);
        const std::vector<scene::Node*> picked = selectedMaterials(mList);
        if (picked.empty())
            return;
        const bool one = picked.size() == 1;
        const std::string path = picked.front()->path();
        QMenu menu(this);
        menu.addAction(icon("brush"), "Assign", [path] { runUi("assignMaterial", {{"args", json::array({path})}}); })->setEnabled(one);
        menu.addAction(icon("pointer"), "Select Users", [paths = materialPaths(picked)] { runUi("selectByMaterial", {{"args", paths}}); });
        menu.addSeparator();
        QAction* clear = menu.addAction(icon("photo-off"), one ? QString("Clear Texture Maps") : QString("Clear Texture Maps (%1)").arg(picked.size()),
                                        [paths = materialPaths(picked)] { runUi("clearMaterialTextures", {{"args", paths}}); });
        clear->setEnabled(std::any_of(picked.begin(), picked.end(), [](const scene::Node* n) { return hasTextureMaps(*n); }));
        menu.addSeparator();
        menu.addAction(icon("copy-plus"), one ? QString("Create Material Instance") : QString("Create Material Instances (%1)").arg(picked.size()),
                       [this, paths = materialPaths(picked)] {
                           if (const json made = createInstances(paths); !made.empty())
                               showMaterial(made.back().get<std::string>());
                       });
        menu.addAction(icon("copy"), "Duplicate", [this, path] {
            if (const json name = runUi("duplicateMaterial", {{"args", {path}}}); name.is_string())
                showMaterial(name.get<std::string>());
        })->setEnabled(one);
        scene::Graph& graph = scene::Graph::current();
        std::vector<scene::Node*> instances;
        for (scene::Node* n : picked)
            if (scene::materials::parentOf(graph, *n))
                instances.push_back(n);
        menu.addAction(icon("arrow-back-up"), "Reset Overrides", [paths = materialPaths(instances)] {
            UndoChunk chunk("Reset Overrides");
            for (const json& p : paths)
                runUi("setMaterialOverride", {{"args", json::array({p})}, {"all", true}, {"on", false}});
        })->setEnabled(std::ranges::any_of(instances, [&](const scene::Node* n) { return !scene::materials::overrides(graph, *n).empty(); }));
        menu.addAction(icon("link-off"), "Make Unique", [paths = materialPaths(instances)] { runUi("makeMaterialUnique", {{"args", paths}}); })
            ->setEnabled(!instances.empty());
        menu.addSeparator();
        menu.addAction(icon("pencil"), "Rename", [this, item] { mList->editItem(item); })->setEnabled(one);
        menu.addAction(icon("trash"), one ? QString("Delete") : QString("Delete (%1)").arg(picked.size()), deleteMaterial);
        std::vector<scene::Node*> own = picked;
        std::erase_if(own, [](const scene::Node* n) { return n->referenceId() != 0; });
        const std::vector<scene::Node*> unused = scene::materials::unused(graph, own);
        menu.addAction(icon("trash-x"), one ? QString("Delete If Unused") : QString("Delete If Unused (%1)").arg(unused.size()),
                       [paths = materialPaths(unused)] { runUi("deleteUnusedMaterials", {{"args", paths}}); })
            ->setEnabled(!unused.empty());
        menu.exec(mList->viewport()->mapToGlobal(at));
    });
    connect(mList, &QListWidget::currentItemChanged, this, [this](QListWidgetItem* item) { pickRow(item); });
    connect(mList, &QListWidget::itemChanged, this, [this](QListWidgetItem* item) {
        if (isDefaultRow(item))
            return;
        scene::Node* n = current();
        std::string wanted = item->text().toStdString();
        if (n && wanted != n->name())
            runUi("renameMaterial", {{"args", json::array({n->path(), wanted})}});
        scheduleRefresh();
    });

    mListener = scene::Graph::current().addListener([this](scene::Change c, scene::NodeId) {
        if (c == scene::Change::Selection)
            QTimer::singleShot(0, this, [this] { followSelection(); });
        scheduleRefresh();
    });
    mTextureListener = textures::addListener([this] { scheduleRefresh(); });
    refreshList();
    fitWidth();
}

MaterialEditor::~MaterialEditor()
{
    scene::Graph::current().removeListener(mListener);
    textures::removeListener(mTextureListener);
}

scene::Node* MaterialEditor::current() const
{
    scene::Node* n = scene::Graph::current().node(mNode);
    return n && n->type().isA("material") ? n : nullptr;
}

std::string MaterialEditor::currentName() const
{
    if (scene::Node* n = current())
        return n->path();
    return mDefaultShown ? std::string(scene::materials::kDefaultSlot) : std::string();
}

void MaterialEditor::pickRow(QListWidgetItem* item)
{
    const bool def = isDefaultRow(item);
    scene::Node* n = item && !def ? scene::materials::find(scene::Graph::current(), item->text().toStdString()) : nullptr;
    scene::NodeId id = n ? n->id() : scene::kNoNode;
    if (id != mNode || def != mDefaultShown)
    {
        mNode = id;
        mDefaultShown = def;
        rebuild();
    }
}

void MaterialEditor::showMaterial(const std::string& name)
{
    refreshList();
    auto items = mList->findItems(QString::fromStdString(name), Qt::MatchExactly);
    if (!items.isEmpty())
        mList->setCurrentItem(items.front(), QItemSelectionModel::ClearAndSelect);
}

void MaterialEditor::followSelection()
{
    scene::Graph& g = scene::Graph::current();
    if (g.selection().empty())
        return;
    scene::Node* n = g.node(g.selection().back());
    if (!n || !n->type().isA("mesh"))
        return;
    g.evaluate();
    const scene::MeshPtr& mesh = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    if (!mesh)
        return;
    bool unmapped = false;
    for (const auto& [slot, faces] : scene::materials::slotUsage(*mesh))
    {
        if (scene::materials::find(g, slot))
        {
            showMaterial(slot);
            return;
        }
        unmapped = true;
    }
    if (unmapped)
        showMaterial(scene::materials::kDefaultSlot);
}

void MaterialEditor::scheduleRefresh()
{
    if (mQueued)
        return;
    mQueued = true;
    // While a drag edits the scene every frame, the fields catch up ten times a second instead of every frame.
    QTimer::singleShot(QGuiApplication::mouseButtons() != Qt::NoButton ? 100 : 0, this, [this] {
        mQueued = false;
        refreshList();
        if (!current() && mNode != scene::kNoNode)
        {
            mNode = scene::kNoNode;
            rebuild();
        }
        updateValues();
    });
}

void MaterialEditor::refreshList()
{
    LILA_ZONE();
    scene::Graph& g = scene::Graph::current();
    std::vector<std::string> names;
    std::vector<int> depths;
    for (const auto& [n, depth] : materialTree(g))
    {
        names.push_back(n->name());
        depths.push_back(depth);
    }
    // The built-in default heads the list, unless a material of that name has taken its slot.
    const bool defaultRow = !scene::materials::find(g, scene::materials::kDefaultSlot);
    if (defaultRow)
    {
        names.insert(names.begin(), scene::materials::kDefaultSlot);
        depths.insert(depths.begin(), 0);
    }
    bool same = int(names.size()) == mList->count() && (!defaultRow || isDefaultRow(mList->item(0)));
    for (int i = 0; same && i < mList->count(); ++i)
        same = mList->item(i)->text().toStdString() == names[size_t(i)] && mList->item(i)->data(kDepthRole).toInt() == depths[size_t(i)];
    if (same)
    {
        applyFilter();
        return;
    }
    const bool keepDefault = mDefaultShown && defaultRow;
    const std::string keep = current() ? current()->name() : std::string();
    {
        QSignalBlocker block(mList);
        mList->clear();
        for (size_t i = 0; i < names.size(); ++i)
        {
            auto* item = new QListWidgetItem(QString::fromStdString(names[i]), mList);
            const bool def = defaultRow && i == 0;
            item->setData(kDepthRole, depths[i]);
            if (def)
            {
                item->setData(Qt::UserRole, true);
                item->setToolTip("Built-in neutral material, on faces with no other. Read-only.");
                item->setForeground(mList->palette().color(QPalette::Disabled, QPalette::Text));
            }
            else
                item->setFlags(item->flags() | Qt::ItemIsEditable);
            if (def ? keepDefault : !keep.empty() && names[i] == keep)
                mList->setCurrentItem(item);
        }
        if (!mList->currentItem() && keep.empty() && !keepDefault && mList->count())
            mList->setCurrentRow(defaultRow && mList->count() > 1 ? 1 : 0);
    }
    pickRow(mList->currentItem());
    applyFilter();
}

void MaterialEditor::applyFilter()
{
    LILA_ZONE();

    scene::Graph& g = scene::Graph::current();
    PrefStore& p = PrefStore::get();
    const bool hideReferenced = p.value<bool>("general", kHideReferenced, false);
    const int64_t models = p.value<int64_t>("general", kModelFilter, 0), blends = p.value<int64_t>("general", kBlendFilter, 0);
    std::optional<std::set<std::string>> used, onSelection;
    std::set<const scene::Node*> unused;
    const bool usage = p.value<bool>("general", kHideUnused, false) || p.value<bool>("general", kSelectionOnly, false);
    if (usage)
        g.evaluate();
    if (p.value<bool>("general", kHideUnused, false))
    {
        used = usedMaterials(g, g.nodes());
        const std::vector<scene::Node*> nodes = scene::materials::unused(g, scene::materials::all(g));
        unused.insert(nodes.begin(), nodes.end());
    }
    if (p.value<bool>("general", kSelectionOnly, false))
        onSelection = usedMaterials(g, {g.selection().begin(), g.selection().end()});
    static const QRegularExpression separators(R"([\s,]+)");
    const QStringList terms = mFilter->text().split(separators, Qt::SkipEmptyParts);
    auto nameMatches = [&](const QListWidgetItem* item) {
        for (const QString& term : terms)
        {
            const bool glob = term.contains('*') || term.contains('?') || term.contains('[');
            if (glob ? outliner::globMatch(term.toStdString(), item->text().toStdString()) : item->text().contains(term, Qt::CaseInsensitive))
                return true;
        }
        return terms.isEmpty();
    };
    for (int i = 0; i < mList->count(); ++i)
    {
        QListWidgetItem* item = mList->item(i);
        const std::string name = item->text().toStdString();
        bool hide = !nameMatches(item);
        // The built-in default is Default Lit and opaque.
        scene::Node* n = isDefaultRow(item) ? nullptr : scene::materials::find(g, name);
        const int64_t model = n ? n->as<int64_t>(kShadingModel) : 0, blend = n ? n->as<int64_t>(kBlendMode) : 0;
        hide = hide || (hideReferenced && n && n->referenceId() != 0);
        hide = hide || (models && !(models & (int64_t(1) << model))) || (blends && !(blends & (int64_t(1) << blend)));
        hide = hide || (used && (n ? unused.contains(n) : !used->count(name))) || (onSelection && !onSelection->count(name));
        item->setHidden(hide);
    }
}

void MaterialEditor::setAttr(int attr, const json& value)
{
    scene::Node* n = current();
    if (!n)
        return;
    runUi("setAttr", {{"args", json::array({n->path() + "." + n->type().attrs[size_t(attr)].name, value})}});
}

void MaterialEditor::rebuild()
{
    LILA_ZONE();

    mUpdaters.clear();
    while (QLayoutItem* item = mBodyLayout->takeAt(0))
    {
        // Hidden now: a deferred delete leaves the old body drawn over the new one until the event loop runs.
        if (QWidget* w = item->widget())
        {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    scene::Node* n = current();
    mAssign->setEnabled(n || mDefaultShown);
    mSelectUsers->setEnabled(n || mDefaultShown);
    mDelete->setEnabled(n != nullptr);
    mInstance->setEnabled(n != nullptr);
    if (!n && mDefaultShown)
    {
        requestPreview();
        auto* hint = new QLabel("Built-in neutral material. Read-only.", mBody);
        mBodyLayout->addWidget(hint);
        mBodyLayout->addStretch();
        return;
    }
    if (!n)
    {
        mPreviewGen++;
        mPreview->clear();
        auto* hint = new QLabel("No material. Click + to create one, or pick one in the list.", mBody);
        hint->setForegroundRole(QPalette::PlaceholderText);
        hint->setWordWrap(true);
        mBodyLayout->addWidget(hint);
        mBodyLayout->addStretch();
        return;
    }

    auto* grid = new QGridLayout;
    grid->setColumnStretch(1, 1);
    int row = 0;
    auto label = [&](const char* text) {
        auto* l = new QLabel(text, mBody);
        l->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        grid->addWidget(l, row, 0);
        return l;
    };
    scene::Graph& graph = scene::Graph::current();
    scene::materials::refreshInherited(graph, *n);
    mShownInstance = scene::materials::parentOf(graph, *n) != nullptr;
    // An instance's rows end in an override box: on when the inputs in the row don't follow the parent.
    auto overridable = [&, instance = mShownInstance](int atRow, std::vector<int> attrs, QWidget* dims = nullptr) {
        if (!instance)
            return;
        auto* box = new QCheckBox(mBody);
        box->setObjectName(QString("override:") + qs(n->type().attrs[size_t(attrs.front())].name));
        box->setToolTip("Override: use this material's own value. Off follows the parent.");
        grid->addWidget(box, atRow, 3, Qt::AlignRight | Qt::AlignVCenter);
        connect(box, &QCheckBox::clicked, this, [this, attrs](bool on) {
            scene::Node* m = current();
            if (!m)
                return;
            json call = {{"args", json::array({m->path()})}, {"on", on}};
            for (int a : attrs)
                call["args"].push_back(m->type().attrs[size_t(a)].name);
            runUi("setMaterialOverride", call);
        });
        mUpdaters.push_back([this, box, attrs, dims] {
            scene::Node* m = current();
            if (!m)
                return;
            const scene::Graph& g = scene::Graph::current();
            const bool own = std::ranges::any_of(attrs, [&](int a) { return !scene::materials::inherits(g, *m, a); });
            QSignalBlocker block(box);
            box->setChecked(own);
            if (dims)
                dims->setForegroundRole(own ? QPalette::WindowText : QPalette::PlaceholderText);
        });
    };
    // On an instance, resetting a row means following the parent again.
    auto resetInput = [this](int attr, const std::function<void()>& toDefault) {
        scene::Node* m = current();
        if (m && scene::materials::parentOf(scene::Graph::current(), *m))
            runUi("setMaterialOverride", {{"args", json::array({m->path(), m->type().attrs[size_t(attr)].name})}, {"on", false}});
        else
            toDefault();
    };
    // A middle click on the row's label restores the attribute's default.
    auto resettable = [&](QWidget* l, int attr, QWidget* field) {
        const scene::AttrDef& def = n->type().attrs[size_t(attr)];
        if (std::optional<json> d = valueReset::plugDefault(def))
            onMiddleClickReset(l, [this, attr, resetInput, v = *d] { resetInput(attr, [&] { setAttr(attr, v); }); },
                               mShownInstance ? QString("the parent's value") : QString::fromStdString(valueReset::describe(*d, def.enumNames)), field);
    };
    auto section = [&](const char* text) {
        auto* l = new QLabel(text, mBody);
        QFont f = l->font();
        f.setWeight(QFont::DemiBold);
        l->setFont(f);
        l->setContentsMargins(0, row ? 8 : 0, 0, 2);
        grid->addWidget(l, row++, 0, 1, 3);
    };

    auto color = [&](const char* text, int attr) {
        QLabel* l = label(text);
        auto* b = new QToolButton(mBody);
        b->setIconSize(QSize(36, 18));
        resettable(l, attr, b);
        auto* value = new colorPopup::ValueSlider(mBody);
        value->dragged = [this, attr](const glm::dvec3& c) {
            mDragging = true;
            if (scene::Node* m = current())
            {
                UndoStack::get().setEnabled(false);
                scene::Graph::current().setValue({m->id(), attr, -1}, c);
                UndoStack::get().setEnabled(true);
            }
        };
        value->released = [this, attr](const glm::dvec3& start, const glm::dvec3& c) {
            mDragging = false;
            if (scene::Node* m = current())
            {
                UndoStack::get().setEnabled(false);
                scene::Graph::current().setValue({m->id(), attr, -1}, start);
                UndoStack::get().setEnabled(true);
                if (c != start)
                    setAttr(attr, json::array({c.x, c.y, c.z}));
            }
        };
        // Column 1 only, so the slider ends where the number sliders' tracks do.
        QWidget* field = colorPopup::withEyedropper(b, [this, attr](const glm::dvec3& c) { setAttr(attr, json::array({c.x, c.y, c.z})); }, value);
        grid->addWidget(field, row, 1);
        overridable(row++, {attr}, l);
        connect(b, &QToolButton::clicked, this, [this, b, attr, text] {
            scene::Node* m = current();
            if (!m)
                return;
            const scene::NodeId id = m->id();
            const glm::dvec3 start = m->as<glm::dvec3>(attr);
            // Preview without undo while the picker moves; OK commits once, as one undo step, Cancel puts the start back.
            auto preview = [id, attr](const glm::dvec3& v) {
                scene::Graph& g = scene::Graph::current();
                if (!g.node(id))
                    return;
                UndoStack::get().setEnabled(false);
                g.setValue({id, attr, -1}, v);
                UndoStack::get().setEnabled(true);
            };
            colorPopup::Options o;
            o.value.color = start;
            o.title = text;
            o.changed = [preview](const colorPopup::Value& v) { preview(v.color); };
            const std::optional<colorPopup::Value> picked = colorPopup::exec(colorPopup::placeFor(b), std::move(o));
            preview(start);
            if (picked && current() && current()->id() == id && picked->color != start)
                setAttr(attr, json::array({picked->color.x, picked->color.y, picked->color.z}));
        });
        mUpdaters.push_back([this, b, value, attr] {
            if (scene::Node* m = current())
            {
                const glm::dvec3 c = m->as<glm::dvec3>(attr);
                b->setIcon(swatchIcon(displayColor(c)));
                value->setColor(c);
            }
        });
        return field;
    };

    // A bounded number as a slider field: live without undo while it moves, one undo step once it settles.
    auto slider = [&](const char* text, int attr, double lo, double hi, const QString& unit = {}) {
        QLabel* l = label(text);
        auto* s = new controls::SliderField(mBody);
        s->setRange(lo, hi);
        s->setDecimals(3);
        s->setSingleStep((hi - lo) / 100.0);
        if (!unit.isEmpty())
            s->setSuffix(" " + unit);
        resettable(l, attr, s);
        if (std::optional<json> d = valueReset::plugDefault(n->type().attrs[size_t(attr)]); d && d->is_number())
            setSpinDefault(s, d->get<double>());
        l->setBuddy(s);
        grid->addWidget(s, row, 1, 1, 2);
        overridable(row++, {attr}, l);
        auto* commit = new QTimer(s);
        commit->setSingleShot(true);
        commit->setInterval(300);
        connect(s, &QDoubleSpinBox::valueChanged, this, [this, s, attr, commit](double v) {
            scene::Node* m = current();
            if (!m)
                return;
            if (!commit->isActive())
                s->setProperty("start", m->as<double>(attr));
            mDragging = true;
            UndoStack::get().setEnabled(false);
            scene::Graph::current().setValue({m->id(), attr, -1}, v);
            UndoStack::get().setEnabled(true);
            commit->start();
        });
        connect(commit, &QTimer::timeout, this, [this, s, attr] {
            mDragging = false;
            if (scene::Node* m = current())
            {
                const double v = s->value();
                UndoStack::get().setEnabled(false);
                scene::Graph::current().setValue({m->id(), attr, -1}, s->property("start").toDouble());
                UndoStack::get().setEnabled(true);
                setAttr(attr, v);
            }
        });
        mUpdaters.push_back([this, s, attr, lo, hi, commit] {
            scene::Node* m = current();
            if (!m || commit->isActive())
                return;
            const double v = m->as<double>(attr);
            QSignalBlocker block(s);
            // A value set past the range from a script widens it rather than being clamped here.
            s->setRange(std::min(lo, v), std::max(hi, v));
            s->setValue(v);
        });
        return s;
    };

    // Items show `labels` when given (one per enum name), else the stored enum names.
    auto combo = [&](const char* text, int attr, QStringList labels = {}, const char* tip = nullptr) {
        QLabel* l = label(text);
        auto* c = new QComboBox(mBody);
        // Long enum labels would otherwise set the panel's minimum width.
        c->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        c->setMinimumContentsLength(8);
        if (tip)
            c->setToolTip(tip);
        resettable(l, attr, c);
        resettable(c, attr, c);
        const auto& names = n->type().attrs[size_t(attr)].enumNames;
        for (size_t i = 0; i < names.size(); ++i)
            c->addItem(i < size_t(labels.size()) ? labels[qsizetype(i)] : QString::fromStdString(names[i]));
        choiceTips::apply(c, choiceTips::forAttr(n->type().attrs[size_t(attr)]));
        grid->addWidget(c, row, 1, 1, 2);
        overridable(row++, {attr}, l);
        connect(c, &QComboBox::activated, this, [this, attr](int i) { setAttr(attr, i); });
        mUpdaters.push_back([this, c, attr] {
            if (scene::Node* m = current())
            {
                QSignalBlocker block(c);
                c->setCurrentIndex(int(m->as<int64_t>(attr)));
                choiceTips::refresh(c);
            }
        });
    };

    // Read once per refresh, ahead of the rows that show it.
    auto bound = std::make_shared<BoundSet>();
    mUpdaters.push_back([this, bound] {
        if (scene::Node* m = current())
            *bound = boundSet(*m);
    });

    auto texture = [&](const char* text, const char* channel, int attr) {
        QLabel* l = label(text);
        auto* box = new ImagePicker(nullptr, text, mBody);
        grid->addWidget(box, row, 1, 1, 2);
        overridable(row++, {attr}, l);
        box->setExtraItems(setItems);
        // A file or None stops the map's own texture set pick; a "texset:" row starts one.
        auto apply = [this, channel](const std::string& p) {
            scene::Node* m = current();
            if (!m)
                return;
            json call = {{"args", json::array({m->path()})}, {"channel", channel}};
            if (p.starts_with(kSetValuePrefix))
                call["textureSet"] = p.substr(std::string_view(kSetValuePrefix).size());
            else
            {
                call["path"] = p;
                if (scene::materials::textureSetMaps(*m).contains(channel))
                    call["textureSet"] = "";
            }
            runUi("setMaterialTexture", call);
        };
        box->setResolver([](const std::string& p) { return paths::fromUtf8(scene::materials::resolvePath(p)); });
        box->setProblem([](const std::filesystem::path& f) { return textures::error(paths::toUtf8(f)); });
        // One file goes in this slot whatever its name; several are sorted into slots by name.
        box->setDropMany([this](const std::vector<std::string>& files) {
            if (scene::Node* m = current())
                assignByName(*m, files);
        });
        connect(box, &ImagePicker::chosen, this, [this, apply, attr, channel](const QString& v) {
            scene::Node* m = current();
            if (m && (v.toStdString() != m->as<std::string>(attr) || scene::materials::textureSetMaps(*m).contains(channel)))
                apply(v.toStdString());
        });
        auto* from = new QLabel(mBody);
        from->setObjectName(QString("mapFromSet:") + channel);
        from->setContentsMargins(kPreviewThumb + 6, 0, 0, 0);
        dimLabel(from);
        grid->addWidget(from, row++, 1, 1, 2);
        onMiddleClickReset(l, [apply, attr, resetInput] { resetInput(attr, [&] { apply(""); }); }, mShownInstance ? "the parent's map" : "none", box);
        if (const int first = scene::materials::samplingAttr(attr); first >= 0)
        {
            // Wrap U, wrap V, filter and colour space on a row of their own, shown while the map is set.
            auto* opts = new QWidget(mBody);
            auto* oh = new QHBoxLayout(opts);
            oh->setContentsMargins(kPreviewThumb + 6, 0, 0, 0);
            const char* tips[4] = {"What the map shows past its edges along U.", "What the map shows past its edges along V.",
                                   "Linear: smooth, mipmapped. Nearest: hard texels, for pixel art.",
                                   "How the file's values are read. Auto: sRGB for colour maps, linear for data maps. EXR and HDR "
                                   "are always linear."};
            const QString autoSpace = scene::materials::colorMap(attr) ? "Auto (sRGB)" : "Auto (Linear)";
            for (int k = 0; k < 4; ++k)
            {
                auto* c = new QComboBox(opts);
                c->setToolTip(tips[k]);
                c->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
                c->setMinimumContentsLength(5);
                const QStringList labels = k < 2    ? QStringList{"Repeat", "Clamp", "Mirror", "Black"}
                                           : k == 2 ? QStringList{"Linear", "Nearest"}
                                                    : QStringList{autoSpace, "sRGB", "Linear"};
                for (const QString& s : labels)
                    c->addItem(k == 0 ? "U: " + s : k == 1 ? "V: " + s : s);
                oh->addWidget(c, 1);
                resettable(c, first + k, c);
                connect(c, &QComboBox::activated, this, [this, a = first + k](int i) { setAttr(a, i); });
                mUpdaters.push_back([this, c, a = first + k] {
                    if (scene::Node* m = current())
                    {
                        QSignalBlocker block(c);
                        c->setCurrentIndex(int(m->as<int64_t>(a)));
                    }
                });
            }
            grid->addWidget(opts, row, 1, 1, 2);
            overridable(row, {first, first + 1, first + 2, first + 3});
            QWidget* ownBox = mShownInstance ? grid->itemAtPosition(row, 3)->widget() : nullptr;
            ++row;
            mUpdaters.push_back([this, opts, ownBox, attr] {
                if (scene::Node* m = current())
                {
                    const bool shown = !m->as<std::string>(attr).empty();
                    opts->setVisible(shown);
                    if (ownBox)
                        ownBox->setVisible(shown);
                }
            });
        }
        mUpdaters.push_back([this, box, l, from, attr, bound] {
            scene::Node* m = current();
            if (!m)
                return;
            box->setValue(m->as<std::string>(attr));
            // The slot stays editable under a texture set: it is what draws again once the set lets go of it.
            auto it = bound->from.find(attr);
            const bool replaced = it != bound->from.end();
            l->setEnabled(!replaced);
            // The Texture Set row already names the whole set; only a map taken from another set says so here.
            from->setVisible(replaced && it->second != scene::materials::textureSet(*m));
            if (replaced)
                from->setText("From texture set " + qs(it->second));
            const QString tip = replaced ? QString("Not drawn: texture set %1 supplies this map in the viewport.").arg(qs(it->second)) : QString();
            l->setToolTip(tip);
            box->setToolTip(tip);
        });
    };

    auto check = [&](const char* text, int attr) -> QCheckBox* {
        auto* c = new QCheckBox(text, mBody);
        grid->addWidget(c, row, 1, 1, 2);
        overridable(row++, {attr}, c);
        resettable(c, attr, c);
        connect(c, &QCheckBox::toggled, this, [this, attr](bool on) { setAttr(attr, on); });
        mUpdaters.push_back([this, c, attr] {
            if (scene::Node* m = current())
            {
                QSignalBlocker block(c);
                c->setChecked(m->as<bool>(attr));
            }
        });
        return c;
    };

    auto intSpin = [&](const char* text, int attr, int lo, int hi) {
        QLabel* l = label(text);
        auto* spin = new QSpinBox(mBody);
        spin->setRange(lo, hi);
        spin->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
        resettable(l, attr, spin);
        if (std::optional<json> d = valueReset::plugDefault(n->type().attrs[size_t(attr)]))
            setSpinDefault(spin, d->get<double>());
        grid->addWidget(spin, row, 1, 1, 2, Qt::AlignLeft);
        overridable(row++, {attr}, l);
        connect(spin, &QSpinBox::valueChanged, this, [this, attr](int v) { setAttr(attr, v); });
        mUpdaters.push_back([this, spin, attr] {
            if (scene::Node* m = current())
            {
                QSignalBlocker block(spin);
                spin->setValue(int(m->as<int64_t>(attr)));
            }
        });
    };

    label("Parent");
    auto* parentPick = new QComboBox(mBody);
    parentPick->setObjectName("materialParent");
    parentPick->setToolTip("The material this one is an instance of. It follows the parent in everything it doesn't override.");
    parentPick->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    parentPick->setMinimumContentsLength(8);
    auto* openParent = new QToolButton(mBody);
    openParent->setObjectName("materialParentOpen");
    openParent->setIcon(icon("corner-left-up"));
    openParent->setToolTip("Edit Parent");
    auto* parentRow = new QHBoxLayout;
    parentRow->setContentsMargins(0, 0, 0, 0);
    parentRow->setSpacing(3);
    parentRow->addWidget(parentPick, 1);
    parentRow->addWidget(openParent);
    grid->addLayout(parentRow, row++, 1, 1, 2);
    connect(parentPick, &QComboBox::activated, this, [this, parentPick](int i) {
        scene::Node* m = current();
        const std::string to = parentPick->itemData(i).toString().toStdString();
        const scene::Node* now = m ? scene::materials::parentOf(scene::Graph::current(), *m) : nullptr;
        if (m && to != (now ? now->path() : std::string()))
            runUi("setMaterialParent", {{"args", to.empty() ? json::array({m->path()}) : json::array({m->path(), to})}});
    });
    connect(openParent, &QToolButton::clicked, this, [this] {
        const scene::Node* m = current();
        if (const scene::Node* parent = m ? scene::materials::parentOf(scene::Graph::current(), *m) : nullptr)
            showMaterial(parent->name());
    });
    mUpdaters.push_back([this, parentPick, openParent] {
        scene::Graph& g = scene::Graph::current();
        scene::Node* m = current();
        if (!m || parentPick->view()->isVisible())
            return;
        const scene::Node* parent = scene::materials::parentOf(g, *m);
        QSignalBlocker block(parentPick);
        parentPick->clear();
        parentPick->addItem("None", QString());
        // Its own instances can't be its parent, so they aren't offered.
        for (scene::Node* other : scene::materials::ordered(g))
            if (scene::materials::parentProblem(g, m->id(), other->id()).empty())
                parentPick->addItem(qs(other->name()), qs(other->path()));
        parentPick->setCurrentIndex(std::max(0, parent ? parentPick->findData(qs(parent->path())) : 0));
        openParent->setVisible(parent != nullptr);
    });
    // Instances have override boxes, so gaining or losing the parent rebuilds the panel.
    mUpdaters.push_back([this] {
        const scene::Node* m = current();
        if (m && (scene::materials::parentOf(scene::Graph::current(), *m) != nullptr) != mShownInstance)
            QTimer::singleShot(0, this, [this] { rebuild(); });
    });

    section("Shading");
    combo("Shading Model", kShadingModel, shadingModelLabels(),
          "Default Lit: Unreal's default lit.\nPainterly: brush strokes bend the normal and a palette recolours light and shadow.\n"
          "Toon: stepped light and shadow with a rim.\nFoliage: soft gradient shading lit through from behind.\n"
          "Unlit: the base colour as it is, plus emissive. Lighting doesn't change it.\nSkin: light scattering under the surface.\n"
          "Cloth: a velvet sheen at grazing angles.\nClearcoat: a glossy layer over the base.\n"
          "Hair: highlights stretched across the strands, for hair cards.\nEye: an iris under a glossy cornea (UVs centred on the pupil).\n"
          "Volume: fog, smoke or cloud filling the mesh (or its geometry nodes' density grid) in place of a surface.");
    mShownModel = int(n->as<int64_t>(kShadingModel));
    // Each model shows only its own inputs, so switching the model rebuilds the panel.
    mUpdaters.push_back([this] {
        scene::Node* m = current();
        if (m && int(m->as<int64_t>(kShadingModel)) != mShownModel)
            QTimer::singleShot(0, this, [this] { rebuild(); });
    });
    switch (ShadingModel(mShownModel))
    {
    case ShadingModel::Painterly:
        slider("Strength", kPainterlyStrength, 0.0, 1.0);
        texture("Stroke Sheet", "stroke", kStrokeMap);
        combo("Mapping", kStrokeMapping, {"Object", "World", "Screen", "UV"},
              "Object: triplanar in object space, strokes move with the object.\nWorld: triplanar in world space.\n"
              "Screen: strokes keep their size on screen at any distance.\nUV: along the UVs, for baking.");
        slider("Stroke Normal", kStrokeNormal, 0.0, 1.0);
        slider("Stroke Scale", kStrokeScale, 1.0, 200.0);
        slider("Layer Ratio", kStrokeLayerRatio, 1.0, 8.0);
        intSpin("Palette Colors", kPaletteCount, 2, 4);
        color("Shadow Color", kPaletteShadow);
        color("Light Color", kPaletteLight);
        color("Accent Color", kPaletteAccent);
        slider("Contrast", kPaletteContrast, 0.0, 1.0);
        slider("Stroke Spread", kPaletteSpread, 0.0, 1.0);
        slider("Specular Tint", kSpecularTint, 0.0, 1.0);
        check("Boil", kBoil);
        slider("Boil FPS", kBoilFps, 1.0, 24.0);
        break;
    case ShadingModel::Toon:
        color("Light Tint", kToonLightTint);
        color("Shadow Color", kToonShadowColor);
        slider("Threshold", kToonThreshold, -1.0, 1.0);
        slider("Softness", kToonSoftness, 0.0, 0.5);
        slider("Outer Band", kToonOuterOffset, 0.0, 1.0);
        color("Outer Color", kToonOuterColor);
        color("Rim Color", kRimColor);
        slider("Rim Width", kRimWidth, 0.0, 1.0);
        slider("Rim Strength", kRimStrength, 0.0, 2.0);
        slider("Hair Band", kToonHairBand, 0.0, 2.0);
        slider("Band Width", kToonBandWidth, 0.0, 1.0);
        slider("Band Shift", kToonBandShift, -1.0, 1.0);
        break;
    case ShadingModel::Foliage:
        color("Bottom Color", kFoliageBottomColor);
        color("Top Color", kFoliageTopColor);
        slider("Gradient", kFoliageGradient, 0.0, 1.0);
        slider("Bottom Shadow", kFoliageBottomShadow, 0.0, 1.0);
        slider("Top Highlight", kFoliageTopHighlight, 0.0, 1.0);
        slider("Translucency", kFoliageTranslucency, 0.0, 1.0);
        slider("Wrap", kFoliageWrap, 0.0, 1.0);
        break;
    case ShadingModel::Skin:
        color("Subsurface Color", kSubsurfaceColor);
        slider("Subsurface", kSubsurfaceAmount, 0.0, 1.0);
        break;
    case ShadingModel::Cloth:
        color("Sheen Color", kSheenColor);
        slider("Sheen Roughness", kSheenRoughness, 0.0, 1.0);
        break;
    case ShadingModel::Clearcoat:
        slider("Clearcoat", kClearcoat, 0.0, 1.0);
        slider("Clearcoat Roughness", kClearcoatRoughness, 0.0, 1.0);
        break;
    case ShadingModel::Hair:
        slider("Anisotropy", kAnisotropy, 0.0, 1.0);
        slider("Strand Rotation", kAnisotropyRotation, -180.0, 180.0, QString(QChar(0x00B0)));
        slider("Highlight Shift", kHairShift, 0.0, 1.0);
        break;
    case ShadingModel::Eye:
        slider("Iris Radius", kIrisRadius, 0.0, 0.5);
        slider("Iris Depth", kIrisDepth, 0.0, 1.0);
        slider("Limbal Ring", kLimbalRing, 0.0, 1.0);
        slider("Cornea", kClearcoat, 0.0, 1.0);
        slider("Cornea Roughness", kClearcoatRoughness, 0.0, 1.0);
        break;
    default: break;
    }

    auto finish = [&] {
        auto* gridHost = new QWidget(mBody);
        gridHost->setLayout(grid);
        mBodyLayout->addWidget(gridHost);
        mBodyLayout->addStretch();
        updateValues();
    };
    // A volume has no surface, so its own inputs replace the surface, emissive and blending sections.
    if (ShadingModel(mShownModel) == ShadingModel::Volume)
    {
        section("Volume");
        slider("Density", kVolumeDensity, 0.0, 10.0, "/m");
        color("Scatter Color", kVolumeScatterColor);
        color("Absorption Color", kVolumeAbsorptionColor);
        slider("Anisotropy", kVolumeAnisotropy, -0.95, 0.95);
        slider("Emission Strength", kVolumeEmissionStrength, 0.0, 20.0);
        QWidget* emission = color("Emission Color", kVolumeEmissionColor);
        mUpdaters.push_back([this, emission] {
            if (scene::Node* m = current())
                emission->setEnabled(m->as<double>(kVolumeEmissionStrength) > 0.0);
        });
        slider("Voxel Size", kVolumeVoxelSize, 0.0, 50.0, "cm");
        slider("Edge Fade", kVolumeEdgeFade, 0.0, 100.0, "cm");
        section("Clouds");
        slider("Noise", kVolumeNoise, 0.0, 1.0);
        std::vector<QWidget*> noiseRows{slider("Scale", kVolumeNoiseScale, 1.0, 1000.0, "cm"), slider("Coverage", kVolumeNoiseCoverage, 0.0, 1.0),
                                        slider("Detail", kVolumeNoiseDetail, 0.0, 10.0), slider("Roughness", kVolumeNoiseRoughness, 0.0, 1.0)};
        mUpdaters.push_back([this, noiseRows] {
            if (scene::Node* m = current())
                for (QWidget* w : noiseRows)
                    w->setEnabled(m->as<double>(kVolumeNoise) > 0.0);
        });
        finish();
        return;
    }

    section("Surface");
    QLabel* setLabel = label("Texture Set");
    auto* setPick = new QComboBox(mBody);
    setPick->setObjectName("materialTextureSet");
    setPick->setToolTip("The texture set drawing this material's maps, in place of the files below. Any number of materials can "
                        "use one set. Painting a mesh with this material paints the set.");
    auto* openSet = new QToolButton(mBody);
    openSet->setObjectName("materialTextureSetOpen");
    openSet->setIcon(icon("node-editor"));
    openSet->setToolTip("Open the texture set in the Texture Graph");
    auto* setRow = new QHBoxLayout;
    setRow->setContentsMargins(0, 0, 0, 0);
    setRow->setSpacing(3);
    setRow->addWidget(setPick, 1);
    setRow->addWidget(openSet);
    grid->addLayout(setRow, row, 1, 1, 2);
    overridable(row++, {kTextureSet, kTextureSetMaps}, setLabel);
    connect(setPick, &QComboBox::activated, this, [this, setPick](int i) { setAttr(kTextureSet, setPick->itemData(i).toString().toStdString()); });
    connect(openSet, &QToolButton::clicked, this, [this] {
        if (scene::Node* m = current(); m && !scene::materials::textureSet(*m).empty())
            openTextureSet(scene::materials::textureSet(*m));
    });
    mUpdaters.push_back([this, setPick, openSet] {
        scene::Node* m = current();
        if (!m)
            return;
        const std::string now = scene::materials::textureSet(*m);
        QSignalBlocker block(setPick);
        setPick->clear();
        setPick->addItem("None", QString());
        for (const std::string& name : tex::setNames(scene::Graph::current()))
            setPick->addItem(icon("texture"), qs(name), qs(name));
        int at = setPick->findData(qs(now));
        if (at < 0 && !now.empty())
        {
            setPick->addItem(qs(now + " (missing)"), qs(now));
            at = setPick->count() - 1;
        }
        setPick->setCurrentIndex(std::max(0, at));
        openSet->setEnabled(!now.empty());
    });
    color("Base Color", kBaseColor);
    texture("Base Color Map", "baseColor", kBaseColorMap);
    check("Instance Color", kInstanceColor)
        ->setToolTip("Colours instances carry (liveries, building palettes) replace the base colour or tint the base colour map. "
                     "Off keeps this material's own colour.");
    check("Second Tone", kInstanceColor2)
        ->setToolTip("Takes the instances' second colour instead: the other tone of a two-tone piece, such as trim against walls.");
    slider("Metallic", kMetallic, 0.0, 1.0);
    texture("Metallic Map", "metallic", kMetallicMap);
    slider("Specular", kSpecular, 0.0, 1.0);
    slider("Roughness", kRoughness, 0.0, 1.0);
    texture("Roughness Map", "roughness", kRoughnessMap);
    slider("Bevel", kBevelRadius, 0.0, 5.0, "cm");
    texture("Occlusion Map", "ambientOcclusion", kAmbientOcclusionMap);
    texture("Packed Map", "orm", kOrmMap);
    combo("Packed Layout", kPackedLayout, {"ORM", "MRO"},
          "ORM: R occlusion, G roughness, B metallic (Unreal's packing).\n"
          "MRO: R metallic, G roughness, B occlusion.\n"
          "CRM maps (cavity in R) use ORM: the channels are laid out the same.");
    texture("Normal Map", "normal", kNormalMap);
    auto* flip = new QCheckBox("Flip Green", mBody);
    flip->setToolTip("The normal map is OpenGL style (green up: Blender, Substance's OpenGL preset). Off is DirectX "
                     "style (green down), Unreal's convention. Sent to Unreal as the texture's Flip Green Channel.");
    grid->addWidget(flip, row, 1, 1, 2);
    overridable(row++, {kNormalFormat}, flip);
    resettable(flip, kNormalFormat, flip);
    connect(flip, &QCheckBox::toggled, this, [this](bool on) { setAttr(kNormalFormat, on ? 1 : 0); });
    mUpdaters.push_back([this, flip] {
        if (scene::Node* m = current())
        {
            QSignalBlocker block(flip);
            flip->setChecked(NormalFormat(m->as<int64_t>(kNormalFormat)) == NormalFormat::OpenGL);
        }
    });
    texture("Height Map", "height", kHeightMap);
    QCheckBox* fromHeight = check("Normals From Height", kNormalFromHeight);
    std::vector<QWidget*> heightFields = {slider("Height Depth", kHeightDepth, 0.0, 20.0, "cm"),
                                          slider("UV Width", kHeightUvWidth, 10.0, 1000.0, "cm"),
                                          slider("UV Height", kHeightUvHeight, 10.0, 1000.0, "cm")};
    mUpdaters.push_back([fromHeight, heightFields] {
        for (QWidget* f : heightFields)
            f->setEnabled(fromHeight->isChecked());
    });
    section("Emissive");
    color("Emissive Color", kEmissiveColor);
    texture("Emissive Map", "emissive", kEmissiveMap);
    slider("Intensity", kEmissiveIntensity, 0.0, 20.0);
    section("Blending");
    combo("Blend Mode", kBlendMode);
    slider("Opacity", kOpacity, 0.0, 1.0);
    slider("Mask Clip", kOpacityMaskClip, 0.0, 1.0);
    check("Two Sided", kTwoSided);
    check("Cull Back Faces", kCullBackFaces);
    QLabel* uvLabel = label("UV Set");
    auto* uv = new QSpinBox(mBody);
    uv->setRange(0, 1);
    uv->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    uv->setButtonSymbols(QAbstractSpinBox::NoButtons);
    resettable(uvLabel, kUvSet, uv);
    if (std::optional<json> d = valueReset::plugDefault(n->type().attrs[size_t(kUvSet)]))
        setSpinDefault(uv, d->get<double>());
    grid->addWidget(uv, row, 1, 1, 2, Qt::AlignLeft);
    overridable(row++, {kUvSet}, uvLabel);
    connect(uv, &QSpinBox::valueChanged, this, [this](int v) { setAttr(kUvSet, v); });
    mUpdaters.push_back([this, uv] {
        if (scene::Node* m = current())
        {
            QSignalBlocker block(uv);
            uv->setValue(int(m->as<int64_t>(kUvSet)));
        }
    });

    finish();
}

void MaterialEditor::updateValues()
{
    LILA_ZONE();
    scene::Node* n = current();
    if (!n)
        return;
    scene::materials::refreshInherited(scene::Graph::current(), *n);
    for (auto& fn : mUpdaters)
        fn();
    requestPreview();
    // Rows just added are shown on the next pass of the event loop; until then they take no room.
    QTimer::singleShot(0, this, [this] { fitWidth(); });
}

void MaterialEditor::fitWidth()
{
    // Set on the scroll area, not the panel: the dock code relaxes the panel's own minimum while its tab is hidden.
    const int rows = mBody->minimumSizeHint().width() + mScroll->verticalScrollBar()->sizeHint().width();
    mScroll->setMinimumWidth(std::max(rows, previewSize() + fontMetrics().averageCharWidth() * 30));
}

void MaterialEditor::requestPreview()
{
    mPreviewTimer->start();
}

void MaterialEditor::renderPreview()
{
    const std::string name = currentName();
    if (name.empty())
        return;
    materialThumbs::SceneOptions o;
    o.size = int(previewSize() * devicePixelRatioF());
    o.shape = PrefStore::get().value<std::string>("general", kPreviewShapePref, "ball");
    if (o.shape == kSelectedShape)
    {
        o.shape = "ball";
        scene::Graph& g = scene::Graph::current();
        for (scene::NodeId id : g.selection())
            if (scene::Node* n = g.node(id); n && n->type().isA("mesh"))
            {
                o.mesh = n->path();
                break;
            }
    }
    mPreviewEpoch = materialsEpoch();
    const int gen = ++mPreviewGen;
    materialThumbs::renderSceneAsync(name, o, [self = QPointer<MaterialEditor>(this), gen](const QImage& img, const std::string& err) {
        if (!self || gen != self->mPreviewGen)
            return;
        if (img.isNull())
        {
            log::warn("Material preview: {}", err);
            self->mPreview->setText("No preview");
            self->mPreview->setToolTip(QString::fromStdString("<b>Preview</b><br>" + err));
            return;
        }
        QPixmap pm = QPixmap::fromImage(img);
        pm.setDevicePixelRatio(self->devicePixelRatioF());
        self->mPreview->setPixmap(pm);
    });
}

namespace
{
/** An object's material slots in export order; middle-drag a row to move it. Double-click edits the material. */
class MaterialSlotList : public QListWidget
{
public:
    explicit MaterialSlotList(scene::NodeId mesh) : mMesh(mesh)
    {
        setSelectionMode(QAbstractItemView::NoSelection);
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setToolTip("Exporters write the slots in this order. Middle-drag a slot to move it. Double-click to edit its material.");
        connect(this, &QListWidget::itemDoubleClicked, this, [](QListWidgetItem* item) {
            const std::string slot = MiddleDragReorder::key(item);
            if (scene::materials::find(scene::Graph::current(), slot))
                runUi("editMaterial", {{"args", json::array({slot})}});
        });
        mDrag = new MiddleDragReorder(this, [] { return 0; }, [this](const std::vector<std::string>& order) {
            if (const scene::Node* n = scene::Graph::current().node(mMesh))
            {
                json args = json::array({n->path()});
                for (const std::string& slot : order)
                    args.push_back(slot);
                runUi("reorderMaterialSlots", {{"args", args}});
            }
            refresh();
        });
        refresh();
    }

    void refresh()
    {
        if (mDrag->dragging())
            return;
        clear();
        scene::Graph& g = scene::Graph::current();
        const scene::Node* n = g.node(mMesh);
        const scene::MeshPtr mesh = n ? n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh) : nullptr;
        if (!mesh)
            return;
        int index = 0;
        for (const auto& [slot, faces] : scene::materials::slotUsage(*mesh))
        {
            auto* item = new QListWidgetItem(QString("%1  %2").arg(index++).arg(QString::fromStdString(slot)), this);
            item->setData(Qt::UserRole, QString::fromStdString(slot));
            item->setToolTip(QString("%1 faces").arg(faces));
        }
        setFixedHeight(std::max(1, count()) * sizeHintForRow(0) + 2 * frameWidth());
    }

private:
    scene::NodeId mMesh;
    MiddleDragReorder* mDrag = nullptr;
};

/** The Material Slots section of a mesh with two or more slots, kept current by a graph listener. */
QWidget* materialSlotsSection(scene::NodeId id)
{
    scene::Graph& g = scene::Graph::current();
    const scene::Node* n = g.node(id);
    const scene::MeshPtr mesh = n ? n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh) : nullptr;
    if (!mesh || scene::materials::slotUsage(*mesh).size() < 2)
        return nullptr;
    auto* list = new MaterialSlotList(id);
    // Deferred: listeners fire mid-edit, when the graph must not be evaluated.
    auto queued = std::make_shared<bool>(false);
    QPointer<MaterialSlotList> guard(list);
    int listener = g.addListener([guard, queued](scene::Change, scene::NodeId) {
        if (*queued || !guard)
            return;
        *queued = true;
        QTimer::singleShot(0, guard, [guard, queued] {
            *queued = false;
            if (guard)
                guard->refresh();
        });
    });
    QObject::connect(list, &QObject::destroyed, [listener] { scene::Graph::current().removeListener(listener); });
    return list;
}
} // namespace

void registerMaterialUi()
{
    attributeEditor::addSection("mesh", "Material Slots", materialSlotsSection);
    scene::materials::registerTypes();
    if (!ops::find("createMaterial"))
        scene::materials::registerCommands();

    actions::add({.id = "window.materialEditor", .label = "Material Editor", .category = "Windows", .run = [] {
                      if (QDockWidget* d = findDock(kMaterialEditorDock))
                          toggleDock(d);
                      else if (auto& e = floatingEditor(); e && e->isVisible())
                          e->close();
                      else
                          showEditor();
                  },
                  .doc = "Create and edit materials and assign them to the selection.",
                  .python = "lila.ui.run_action(\"window.materialEditor\")"});
    actions::add({.id = "material.assignNew", .label = "Assign New Material", .category = "Materials", .run = [] {
                      json name = createAndAssign(true);
                      if (!name.is_string())
                          return;
                      if (MaterialEditor* e = showEditor())
                          e->showMaterial(name.get<std::string>());
                  },
                  .doc = "Create a material and assign it to the selected objects or faces.",
                  .python = "assignMaterial(createMaterial('M_Material'))"});
    actions::add({.id = "material.createInstance", .label = "Create Material Instance", .category = "Materials",
                  .run =
                      [] {
                          const std::string name = instanceOnSelection();
                          if (name.empty())
                              log::warn("Create Material Instance: the selection has no materials");
                          else if (MaterialEditor* e = showEditor())
                              e->showMaterial(name);
                      },
                  .enabled = actions::hasSelection,
                  .doc = "Make an instance of each material on the selected objects or faces and assign it in the material's place.",
                  .python = "assignMaterial(createMaterialInstance('M_Rock'))",
                  .icon = "copy-plus",
                  .keywords = {"material instance constant", "mic", "child material", "material variant", "inherit material", "parent material",
                               "shared material", "linked material"}});
    actions::add({.id = "material.makeUnique", .label = "Make Material Unique", .category = "Materials",
                  .run =
                      [] {
                          scene::Graph& g = scene::Graph::current();
                          std::vector<scene::Node*> instances;
                          for (scene::Node* m : materialsOnSelection())
                              if (scene::materials::parentOf(g, *m))
                                  instances.push_back(m);
                          if (instances.empty())
                              log::warn("Make Material Unique: the selection has no material instances");
                          else
                              runUi("makeMaterialUnique", {{"args", materialPaths(instances)}});
                      },
                  .enabled = actions::hasSelection,
                  .doc = "Turn the material instances on the selected objects into materials of their own, with the values they have.",
                  .python = "makeMaterialUnique('MI_Rock')",
                  .icon = "link-off",
                  .keywords = {"material instance", "break material instance", "unlink material", "clear parent material"}});
    actions::add({.id = "material.editAssigned", .label = "Edit Material", .category = "Materials",
                  .run =
                      [] {
                          if (MaterialEditor* e = showEditor())
                              e->followSelection();
                      },
                  .enabled = actions::hasSelection,
                  .doc = "Open the Material Editor on the selected object's material.",
                  .python = "lila.ui.run_action(\"material.editAssigned\")",
                  .icon = "color-swatch",
                  .keywords = {"material attributes", "show material", "open material editor", "hypershade"}});
    actions::add({.id = "material.clearTextures", .label = "Clear Texture Maps", .category = "Materials",
                  .run =
                      [] {
                          json paths = materialPaths(materialsOnSelection());
                          if (paths.empty())
                              log::warn("Clear Texture Maps: the selection has no materials");
                          else
                              runUi("clearMaterialTextures", {{"args", paths}});
                      },
                  .enabled = actions::hasSelection,
                  .doc = "Clear every texture map on the materials of the selected objects.",
                  .python = "clearMaterialTextures('M_Material', 'M_Other')",
                  .icon = "photo-off",
                  .keywords = {"remove textures", "strip textures", "unassign textures"}});
    actions::add({.id = "material.deleteUnused", .label = "Delete Unused Materials", .category = "Materials",
                  .run =
                      [] {
                          if (const json names = runUi("deleteUnusedMaterials", json::object()); names.is_array())
                              log::info("Delete Unused Materials: {} deleted", names.size());
                      },
                  .doc = "Delete every material in the scene that nothing uses.",
                  .python = "deleteUnusedMaterials()",
                  .icon = "trash-x",
                  .keywords = {"remove unused materials", "clean up materials", "purge materials", "delete unused nodes"}});
    actions::add({.id = "material.assignDefault", .label = "Assign Default Material", .category = "Materials",
                  .run = [] { runUi("assignMaterial", {{"args", json::array({scene::materials::kDefaultSlot})}}); },
                  .enabled = actions::hasSelection,
                  .doc = "Put the selected objects or faces back on the neutral default material.",
                  .python = "assignMaterial('Default')"});
    if (!ops::find("editMaterial"))
        ops::registerCommand({
            .name = "editMaterial",
            .doc = "Show a material in the Material Editor, without assigning it.",
            .positionalDoc = "material",
            .undoable = false,
            .run = [](const Args& a) -> json {
                if (a.positional.empty() || !a.positional[0].is_string())
                    throw CommandError("editMaterial: give a material name");
                std::string name = a.positional[0].get<std::string>();
                if (!scene::materials::find(scene::Graph::current(), name))
                    throw CommandError("editMaterial: " + name + " is not a material");
                if (MaterialEditor* e = showEditor())
                    e->showMaterial(name);
                return name;
            },
        });
    actions::add({.id = "material.textureFolders", .label = "Texture Folders...", .category = "Materials",
                  .run = [] { texturePicker::showFoldersDialog(QApplication::activeWindow()); },
                  .doc = "Choose which folders of the project the texture lists show, for the workspace and this scene.",
                  .python = "textureFolders(include=['Textures/**'], exclude=['**/*_old.*'])"});
    menus::addActions("Texture", {"", "material.createInstance", "material.makeUnique", "material.deleteUnused"});
    actions::add({.id = "viewport.textured", .label = "Textured", .category = "Display",
                  .run =
                      [] {
                          PrefStore::get().set("general", "/viewport/displayMode", "shaded");
                          setMaterialsShown(true);
                      },
                  .doc = "Draws meshes shaded with their materials and textures.",
                  .python = "lila.prefs.set(\"general\", \"/viewport/displayMode\", \"shaded\")\n"
                            "lila.prefs.set(\"general\", \"/viewport/materials\", True)"});
}
} // namespace lila::ui
