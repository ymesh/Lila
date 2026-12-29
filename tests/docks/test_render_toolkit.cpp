#include <doctest/doctest.h>

#include "scene/Anim.h"
#include "scene/RenderSettings.h"
#include "ui/Controls.h"
#include "ui/RenderToolkit.h"

#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>

using namespace lila;
using json = nlohmann::json;

namespace
{
template <class T> T* rowField(QWidget& panel, const char* text)
{
    for (QFormLayout* f : panel.findChildren<QFormLayout*>())
        for (int i = 0; i < f->rowCount(); ++i)
            if (auto* l = f->itemAt(i, QFormLayout::LabelRole); l && l->widget() && qobject_cast<QLabel*>(l->widget()) &&
                                                                qobject_cast<QLabel*>(l->widget())->text() == text)
                if (auto* field = f->itemAt(i, QFormLayout::FieldRole); field && field->widget())
                {
                    if (auto* w = qobject_cast<T*>(field->widget()))
                        return w;
                    return field->widget()->findChild<T*>();
                }
    return nullptr;
}
} // namespace

TEST_CASE("the render range follows playback, goes custom when typed and back when Playback is picked")
{
    json& out = scene::renderSettings().output;
    out = json::object();
    scene::anim::Playback& pb = scene::anim::playback();
    const scene::anim::Playback before = pb;
    pb.minTime = scene::anim::secondsOf(10.0);
    pb.maxTime = scene::anim::secondsOf(40.0);
    ui::RenderToolkit panel;
    auto* range = rowField<ui::controls::Segmented>(panel, "Range");
    auto* start = rowField<QDoubleSpinBox>(panel, "Frames");
    REQUIRE(range);
    REQUIRE(start);
    CHECK(range->current() == 0);
    CHECK(start->value() == 10.0);

    start->setValue(15.0);
    CHECK(range->current() == 1);
    CHECK(out["start"] == 15.0);
    CHECK(out["end"] == 40.0);

    Q_EMIT range->picked(0);
    CHECK(range->current() == 0);
    CHECK_FALSE(out.contains("start"));
    CHECK_FALSE(out.contains("end"));
    CHECK(start->value() == 10.0);

    Q_EMIT range->picked(1);
    CHECK(range->current() == 1);
    CHECK(start->value() == 15.0);

    auto* format = rowField<QComboBox>(panel, "Video Format");
    REQUIRE(format);
    CHECK(format->currentData().toString() == "mp4");
    out["video"] = "C:/x/shot.mp4";
    const int mov = format->findData("mov");
    format->setCurrentIndex(mov);
    Q_EMIT format->activated(mov);
    CHECK(out["container"] == "mov");
    CHECK(out["video"] == "C:/x/shot.mov");
    CHECK(format->currentData().toString() == "mov");
    out = json::object();
    pb = before;
}
