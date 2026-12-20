// The Flurry toolkit: particle presets, the selected simulation's main settings, its state and its output in one panel.

#include "ui/FlurryToolkit.h"

#include "core/Log.h"
#include "gn/Bake.h"
#include "gn/Gn.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "particles/ParticlePresets.h"
#include "scene/Graph.h"
#include "scene/Simulation.h"
#include "ui/Actions.h"
#include "ui/Controls.h"
#include "ui/FileDialog.h"
#include "ui/GraphBackend.h"
#include "ui/NodeEditor.h"
#include "ui/Panels.h"
#include "ui/ParticleUi.h"
#include "ui/SpinScrub.h"

#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QScrollArea>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <chrono>
#include <cmath>
#include <optional>

namespace lila::ui::flurryToolkit
{
namespace
{
using json = nlohmann::json;
constexpr const char* kCollapsed = "/flurryToolkit/collapsed";

struct Field
{
    const char* label;
    const char* node;  // node type in the group
    const char* input; // its input
    int component;     // vector component, -1 for a number
    double lo, hi;     // the fill and drag range; typing goes past it
    int decimals;
    const char* unit;
    const char* tip;
};

constexpr Field kEmission[] = {
    {"Rate", "ParticleEmit", "rate", -1, 0, 500, 1, " /s", "Particles per second. Key or drive it on the modifier to gate emission."},
    {"Lifetime", "ParticleEmit", "lifetime", -1, 0, 10, 2, " s", "Seconds a particle lives."},
    {"Speed", "ParticleEmit", "speed", -1, 0, 1000, 1, " cm/s", "Initial speed along the emission direction."},
    {"Spread", "ParticleEmit", "spread", -1, 0, 180, 1, "°", "Cone half-angle around the direction."},
    {"Size", "ParticleEmit", "size", -1, 0, 5, 3, " cm", "Particle radius."},
};
constexpr Field kMotion[] = {
    {"Gravity", "ParticleGravity", "gravity", 1, -2000, 0, 0, " cm/s²", "Downward pull. Earth's is -980."},
    {"Drag", "ParticleDrag", "drag", -1, 0, 5, 2, "", "Share of the velocity lost per second."},
    {"Turbulence", "ParticleTurbulence", "strength", -1, 0, 1000, 0, "", "Strength of the swirling noise."},
};
constexpr Field kSurface[] = {
    {"Stick", "ParticleCollide", "stick", -1, 0, 1, 2, "", "Chance a hit sticks the particle to the surface."},
    {"Bounce", "ParticleCollide", "bounce", -1, 0, 1, 2, "", "Share of the speed into the surface kept after a hit."},
    {"Slide", "ParticleStickSlide", "slide", -1, 0, 1, 2, "", "Share of gravity that drags stuck particles along the surface."},
    {"Detach Angle", "ParticleStickSlide", "detachAngle", -1, 90, 180, 0, "°",
     "Stuck particles fall where the surface turns this far from upright."},
};

void run(const char* name, const json& call)
{
    try
    {
        ops::execute(name, call, CallSource::UI);
    }
    catch (const std::exception& e)
    {
        log::error("{}", e.what());
    }
}

QLabel* formLabel(const QString& text, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    l->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    l->setFixedWidth(l->fontMetrics().horizontalAdvance("Detach Angle") + 8);
    return l;
}

QLabel* note(const QString& text, QWidget* parent)
{
    auto* l = new QLabel(text, parent);
    l->setWordWrap(true);
    l->setForegroundRole(QPalette::PlaceholderText);
    return l;
}

class Toolkit : public QWidget
{
public:
    explicit Toolkit(QWidget* parent) : QWidget(parent)
    {
        auto* outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        auto* scroll = new QScrollArea(this);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto* body = new QWidget(scroll);
        mLayout = new QVBoxLayout(body);
        mLayout->setContentsMargins(6, 6, 6, 6);
        mLayout->setSpacing(4);
        mLayout->addWidget(controls::section("Presets", makePresets(body), body, kCollapsed, true));
        mTarget = new QLabel(body);
        mTarget->setWordWrap(true);
        mLayout->addWidget(mTarget);
        mSimBox = new QWidget(body);
        auto* v = new QVBoxLayout(mSimBox);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(4);
        v->addWidget(controls::section("Emission", makeEmission(mSimBox), mSimBox, kCollapsed, true));
        v->addWidget(controls::section("Motion", makeFields(mSimBox, kMotion, mMotionForm), mSimBox, kCollapsed, true));
        mSurface = controls::section("Surface", makeSurface(mSimBox), mSimBox, kCollapsed, true);
        v->addWidget(mSurface);
        v->addWidget(controls::section("Display", makeDisplay(mSimBox), mSimBox, kCollapsed, true));
        v->addWidget(controls::section("Output", makeOutput(mSimBox), mSimBox, kCollapsed, true));
        mLayout->addWidget(mSimBox);
        mLayout->addStretch(1);
        scroll->setWidget(body);
        controls::fitScrollWidth(scroll);
        outer->addWidget(scroll);

        mTimer = new QTimer(this);
        QObject::connect(mTimer, &QTimer::timeout, this, [this] { refresh(); });
        mTimer->start(200);
        refresh();
    }

private:
    struct Bound
    {
        const Field* field;
        controls::SliderField* box;
        QFormLayout* form;
    };

    // Which simulation ---------------------------------------------------------------------------------------------

    /** The selected mesh's simulation, else the one shown last while it still exists. */
    std::optional<particles::Simulation> pick()
    {
        scene::Graph& g = scene::Graph::current();
        for (scene::NodeId id : g.selection())
            if (auto s = particles::findSimulation(g, id))
            {
                mMesh = s->mesh;
                return s;
            }
        if (mMesh && g.node(mMesh))
            if (auto s = particles::findSimulation(g, mMesh))
                return s;
        mMesh = scene::kNoNode;
        return std::nullopt;
    }

    std::string meshPath() const { return mMesh ? scene::Graph::current().path(mMesh) : std::string(); }

    // Presets ------------------------------------------------------------------------------------------------------

    QWidget* makePresets(QWidget* parent)
    {
        auto* w = new QWidget(parent);
        auto* v = new QVBoxLayout(w);
        v->setContentsMargins(0, 0, 0, 4);
        v->setSpacing(4);
        std::vector<QWidget*> tiles;
        for (const particles::Preset& p : particles::presets())
        {
            const std::string id = "particles.create." + p.id;
            tiles.push_back(controls::tile(id, particleUi::presetIcon(p.id), w, QString::fromStdString(p.label)));
        }
        v->addWidget(controls::grid(tiles, 4, w));
        v->addWidget(note("Uses the selected mesh as the emitter, and a second selected mesh as the collider.", w));
        return w;
    }

    // Settings -----------------------------------------------------------------------------------------------------

    /** Sets a node input in the group; changes in quick succession, as a drag makes, stay one undo step. */
    void setValue(const std::string& node, const std::string& input, const json& value, const char* label)
    {
        if (!mSim)
            return;
        UndoStack& undo = UndoStack::get();
        const auto now = std::chrono::steady_clock::now();
        const std::string key = node + "." + input;
        const bool merge = mEditKey == key && mEditId != 0 && undo.newestId() == mEditId && now - mEditAt < std::chrono::milliseconds(700);
        const std::string title = std::string("Set ") + label;
        if (!merge || !undo.reopenNewest(title))
            undo.openChunk(title);
        run("gnSetValue", {{"args", {mSim->group, key, value}}});
        undo.closeChunk();
        mEditKey = key;
        mEditAt = now;
        mEditId = undo.newestId();
    }

    /** Rate lives on the modifier when the group exposes it, so keys and drivers on it keep working. */
    bool rateOnModifier() const
    {
        if (!mSim)
            return false;
        for (const gn::GInput& in : mSim->graph.inputs)
            if (in.name == "rate")
                return true;
        return false;
    }

    double fieldValue(const Field& f) const
    {
        if (std::string_view(f.input) == "rate" && rateOnModifier())
        {
            try
            {
                const std::string mod = scene::Graph::current().path(mSim->modifier);
                return ops::execute("getAttr", {{"args", {mod + ".rate"}}}).get<double>();
            }
            catch (const std::exception&)
            {
            }
        }
        const json v = mSim->value(f.node, f.input);
        if (f.component >= 0)
            return v.is_array() && v.size() > size_t(f.component) ? v[size_t(f.component)].get<double>() : 0.0;
        return v.is_number() ? v.get<double>() : 0.0;
    }

    void writeField(const Field& f, double value)
    {
        if (!mSim)
            return;
        const gn::GNode* n = mSim->first(f.node);
        if (!n)
            return;
        if (std::string_view(f.input) == "rate" && rateOnModifier())
        {
            const std::string mod = scene::Graph::current().path(mSim->modifier);
            run("setAttr", {{"args", {mod + ".rate", value}}});
            return;
        }
        json v = value;
        if (f.component >= 0)
        {
            v = mSim->value(f.node, f.input);
            if (!v.is_array() || v.size() < 3)
                v = json::array({0, 0, 0});
            v[size_t(f.component)] = value;
        }
        setValue(n->name, f.input, v, f.label);
    }

    template <size_t N> QWidget* makeFields(QWidget* parent, const Field (&fields)[N], QFormLayout*& formOut)
    {
        auto* w = new QWidget(parent);
        auto* form = new QFormLayout(w);
        form->setContentsMargins(0, 0, 0, 4);
        form->setSpacing(3);
        form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        for (const Field& f : fields)
            addField(form, f, w);
        formOut = form;
        return w;
    }

    /** A middle click restores the default of the node input the field edits. */
    static void setInputDefault(QAbstractSpinBox* box, const char* node, const char* input, int component)
    {
        const gn::NodeDecl* decl = gn::findDecl(node);
        if (!decl)
            return;
        for (const gn::SocketDecl& s : decl->sockets.inputs)
            if (s.id == input)
            {
                const json& d = s.defaultValue;
                if (component >= 0 && d.is_array() && size_t(component) < d.size())
                    setSpinDefault(box, d[size_t(component)].get<double>());
                else if (d.is_number())
                    setSpinDefault(box, d.get<double>());
            }
    }

    void addField(QFormLayout* form, const Field& f, QWidget* parent)
    {
        auto* s = new controls::SliderField(parent);
        s->setObjectName(QString("flurry.") + f.input);
        s->setDecimals(f.decimals);
        s->setRange(std::min(f.lo, -1e7), 1e7);
        if (f.lo >= 0.0)
            s->setMinimum(0.0);
        s->setFillRange(f.lo, f.hi);
        s->setSingleStep((f.hi - f.lo) / 100.0);
        s->setSuffix(QString::fromUtf8(f.unit));
        s->setAlignment(Qt::AlignRight);
        s->setToolTip(QString::fromUtf8(f.label) + "\n" + QString::fromUtf8(f.tip));
        QObject::connect(s, &QDoubleSpinBox::valueChanged, parent, [this, &f](double v) {
            if (!mFilling)
                writeField(f, v);
        });
        setInputDefault(s, f.node, f.input, f.component);
        form->addRow(formLabel(f.label, parent), s);
        mBound.push_back({&f, s, form});
    }

    QWidget* makeEmission(QWidget* parent)
    {
        auto* w = makeFields(parent, kEmission, mEmissionForm);
        mMask = new QLineEdit(w);
        mMask->setPlaceholderText("Whole emitter");
        mMask->setToolTip("Mask Attribute\nA point or face attribute of the emitter that weights where particles come from, such as tearMask "
                          "painted on the eye corners. Empty or missing emits from the whole emitter.");
        QObject::connect(mMask, &QLineEdit::editingFinished, w, [this] {
            if (const gn::GNode* n = mSim ? mSim->first("ParticleEmit") : nullptr)
                setValue(n->name, "maskAttribute", mMask->text().trimmed().toStdString(), "Mask Attribute");
        });
        mEmissionForm->addRow(formLabel("Mask", w), mMask);
        return w;
    }

    QWidget* makeSurface(QWidget* parent)
    {
        auto* w = new QWidget(parent);
        auto* v = new QVBoxLayout(w);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(4);
        auto* colliderRow = new QWidget(w);
        auto* form = new QFormLayout(colliderRow);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(3);
        form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        auto* pick = new QToolButton(colliderRow);
        pick->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        controls::setRole(pick, "push");
        pick->setToolTip("Collider\nWhat the particles hit and stick to. Click to use the selected mesh instead.");
        QObject::connect(pick, &QToolButton::clicked, w, [this] {
            scene::Graph& g = scene::Graph::current();
            for (scene::NodeId id : g.selection())
                if (id != mMesh && g.node(id))
                {
                    run("particleSetCollider", {{"args", {meshPath(), g.path(id)}}});
                    return;
                }
            log::warn("Select the mesh to collide with as well as the simulation's mesh");
        });
        mCollider = pick;
        form->addRow(formLabel("Collider", colliderRow), pick);
        v->addWidget(colliderRow);
        v->addWidget(makeFields(w, kSurface, mSurfaceForm));
        return w;
    }

    QWidget* makeDisplay(QWidget* parent)
    {
        auto* w = new QWidget(parent);
        auto* form = new QFormLayout(w);
        form->setContentsMargins(0, 0, 0, 4);
        form->setSpacing(3);
        form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        mMode = new controls::Segmented(w);
        mMode->add("Points", {}, "A dot per particle, cheapest for millions", 0);
        mMode->add("Spheres", {}, "A small sphere per particle, sized by its radius", 1);
        mMode->add("Hidden", {}, "Draw nothing", 2);
        QObject::connect(mMode, &controls::Segmented::picked, w, [this](int id) {
            mMode->setCurrent(id);
            setDisplay("mode", id == 1 ? "spheres" : id == 2 ? "hidden" : "points", "Display");
        });
        form->addRow(formLabel("Draw As", w), mMode);
        mPointSize = new controls::SliderField(w);
        mPointSize->setRange(0.5, 64.0);
        mPointSize->setFillRange(1.0, 12.0);
        mPointSize->setDecimals(1);
        mPointSize->setSuffix(" px");
        mPointSize->setAlignment(Qt::AlignRight);
        mPointSize->setToolTip("Point Size\nDot size in pixels, when drawn as points.");
        QObject::connect(mPointSize, &QDoubleSpinBox::valueChanged, w, [this](double v) {
            if (!mFilling)
                setDisplay("pointSize", v, "Point Size");
        });
        setInputDefault(mPointSize, "ParticleDisplay", "pointSize", -1);
        form->addRow(formLabel("Point Size", w), mPointSize);
        return w;
    }

    /** Sets a Particle Display input, adding the node after the Simulation zone when the group has none. */
    void setDisplay(const char* input, const json& value, const char* label)
    {
        if (!mSim)
            return;
        if (!mSim->first("ParticleDisplay"))
        {
            run("particleAddDisplay", {{"args", {meshPath()}}});
            mSim = pick();
            if (!mSim || !mSim->first("ParticleDisplay"))
                return;
        }
        setValue(mSim->first("ParticleDisplay")->name, input, value, label);
    }

    QWidget* makeOutput(QWidget* parent)
    {
        auto* w = new QWidget(parent);
        auto* v = new QVBoxLayout(w);
        v->setContentsMargins(0, 0, 0, 4);
        v->setSpacing(2);
        mStatus = note({}, w);
        v->addWidget(mStatus);
        const auto row = [&](const char* label, const char* icon, const char* tip, std::function<void()> fn) {
            QToolButton* b = controls::plainRow(label, icon, tip, w);
            QObject::connect(b, &QToolButton::clicked, w, std::move(fn));
            return b;
        };
        std::vector<QWidget*> rows;
        mCacheButton = row("Cache to Disk", "database", "Save every frame of the playback range and play from disk", [this] {
            run(mCached ? "particleClearCache" : "particleCache", {{"args", {meshPath()}}});
        });
        rows.push_back(mCacheButton);
        rows.push_back(row("Edit Graph", "hierarchy-2", "Open the simulation's nodes in the Node Editor", [this] { editGraph(); }));
        rows.push_back(row("Export USD", "file-export", "Write the simulation as USD points", [this] { exportTo("particleExportUsd", "USD (*.usda)", ".usda"); }));
        rows.push_back(row("Export Alembic", "file-export", "Write the simulation as Alembic points", [this] {
            exportTo("particleExportAlembic", "Alembic (*.abc)", ".abc");
        }));
        rows.push_back(row("Send to Unreal", "send", "A baked Niagara system that plays the simulation in sync", [this] {
            run("unrealSendParticles", {{"args", {meshPath()}}});
        }));
        rows.push_back(row("Bake Textures", "photo", "Cache textures and a layout file, for any engine", [this] {
            run("particleBakeTextures", {{"args", {meshPath()}}});
        }));
        v->addWidget(controls::grid(rows, 2, w));
        return w;
    }

    void exportTo(const char* command, const QString& filter, const QString& extension)
    {
        const QString file = fileDialog::getSaveFileName(this, "Export Particles", QString::fromStdString(scene::Graph::current().node(mMesh)->name()) + extension, filter);
        if (!file.isEmpty())
            run(command, {{"args", {meshPath()}}, {"file", file.toStdString()}});
    }

    static NodeEditor* shownEditor()
    {
        for (NodeEditor* e : NodeEditor::all())
            if (e->isVisible())
                return e;
        return nullptr;
    }

    void editGraph()
    {
        if (!mSim)
            return;
        if (!shownEditor())
            actions::run(json("window.nodeEditor"));
        QTimer::singleShot(0, this, [group = QString::fromStdString(mSim->group)] {
            if (NodeEditor* e = shownEditor())
            {
                e->setBackend(kGeometryNodesBackend);
                e->setGroup(group);
                e->frameAll();
            }
        });
    }

    // Refresh ------------------------------------------------------------------------------------------------------

    void refresh()
    {
        if (!isVisible())
            return;
        mSim = pick();
        mSimBox->setVisible(mSim.has_value());
        if (!mSim)
        {
            mTarget->setText("No particle simulation selected. Pick a preset, or select a mesh that has one.");
            mTarget->setForegroundRole(QPalette::PlaceholderText);
            return;
        }
        scene::Graph& g = scene::Graph::current();
        mTarget->setForegroundRole(QPalette::WindowText);
        mTarget->setText(QString::fromStdString(g.node(mMesh)->name() + "  ·  " + mSim->group));
        mFilling = true;
        for (const Bound& b : mBound)
        {
            const bool present = mSim->first(b.field->node) != nullptr;
            b.form->setRowVisible(b.box, present);
            if (!present || b.box->hasFocus())
                continue;
            const double v = fieldValue(*b.field);
            if (std::abs(b.box->value() - v) > std::pow(10.0, -b.box->decimals()) * 0.5)
                b.box->setValue(v);
        }
        const json mask = mSim->value("ParticleEmit", "maskAttribute");
        if (!mMask->hasFocus())
            mMask->setText(QString::fromStdString(mask.is_string() ? mask.get<std::string>() : std::string()));
        std::string collider = "Emitter";
        if (const gn::GNode* info = mSim->first("ObjectInfo"))
            if (auto it = info->values.find("object"); it != info->values.end() && it->is_string() && !it->get<std::string>().empty())
                collider = it->get<std::string>();
        mCollider->setText(QString::fromStdString(collider));
        mSurface->setVisible(mSim->first("ParticleCollide") || mSim->first("ParticleStickSlide"));
        const json mode = mSim->value("ParticleDisplay", "mode");
        const std::string m = mode.is_string() ? mode.get<std::string>() : "points";
        mMode->setCurrent(m == "spheres" ? 1 : m == "hidden" ? 2 : 0);
        mPointSize->setEnabled(m == "points");
        const json size = mSim->value("ParticleDisplay", "pointSize");
        if (!mPointSize->hasFocus())
            mPointSize->setValue(size.is_number() ? size.get<double>() : 3.0);
        mFilling = false;

        const gn::GNode* bake = mSim->first("Bake");
        mCached = bake && gn::isBaked(*bake);
        mCacheButton->setText(mCached ? "Clear Disk Cache" : "Cache to Disk");
        const gn::GeometryPtr geom = gn::modifierGeometry(mSim->modifier);
        const size_t count = geom && geom->points ? size_t(geom->points->numPoints()) : 0;
        const int64_t frame = scene::sim::frameOf(g.time());
        mStatus->setText(QString("%1 particles at frame %2%3").arg(count).arg(frame).arg(mCached ? ", playing from disk" : ""));
    }

    QVBoxLayout* mLayout = nullptr;
    QLabel* mTarget = nullptr;
    QWidget* mSimBox = nullptr;
    QWidget* mSurface = nullptr;
    QFormLayout* mEmissionForm = nullptr;
    QFormLayout* mMotionForm = nullptr;
    QFormLayout* mSurfaceForm = nullptr;
    QLineEdit* mMask = nullptr;
    QToolButton* mCollider = nullptr;
    controls::Segmented* mMode = nullptr;
    controls::SliderField* mPointSize = nullptr;
    QLabel* mStatus = nullptr;
    QToolButton* mCacheButton = nullptr;
    QTimer* mTimer = nullptr;
    std::vector<Bound> mBound;
    std::optional<particles::Simulation> mSim;
    scene::NodeId mMesh = scene::kNoNode;
    bool mFilling = false;
    bool mCached = false;
    std::string mEditKey;
    std::chrono::steady_clock::time_point mEditAt;
    uint64_t mEditId = 0;
};
} // namespace

void registerPanel()
{
    panels::add({.id = "flurryToolkit",
                 .title = "Particles",
                 .create = [](QWidget* parent) -> QWidget* { return new Toolkit(parent); },
                 .area = Qt::LeftDockWidgetArea,
                 .icon = "sparkles",
                 .open = false,
                 .toggleAction = "window.flurryToolkit",
                 .keywords = {"particles", "flurry", "vfx", "niagara", "tears", "sparks", "rain", "snow", "emitter"},
                 .docs = "particles"});
}
} // namespace lila::ui::flurryToolkit
