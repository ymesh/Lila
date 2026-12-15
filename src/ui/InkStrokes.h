#pragma once

#include "core/Export.h"
#include "geo/InkStrokes.h"
#include "render/FrameState.h"

#include <glm/glm.hpp>

#include <vector>

namespace lila::scene
{
class Graph;
class Node;
}

namespace lila::ui::inkStrokes
{
/** How one Line Set draws its strokes. */
struct Style
{
    geo::ink::StrokeOptions options;
    float width = 2.0f; // device pixels
    float taper = 0.0f; // fraction of the stroke's length each end thins over
    glm::vec4 color{0.01f, 0.01f, 0.01f, 1.0f}; // linear rgb, opacity
    enum class Hidden
    {
        Off,
        Faint,
        Dashed,
    };
    Hidden hidden = Hidden::Off;
    float hiddenOpacity = 0.3f;
    float dash = 0.0f; // device pixels; 0 solid
    float gap = 4.0f;
};

/** A Line Set's stroke attributes (scene/Ink.h). */
LILA_UI_API Style styleOf(const scene::Node& set);

/** One mesh draw and the style to stroke it with. */
struct Entry
{
    const render::MeshDraw* draw = nullptr;
    const Style* style = nullptr;
};

/** World-space strokes of one placement, as Lila would draw them: for inkBake and tests as well as the viewport. */
LILA_UI_API std::vector<geo::ink::Stroke> worldStrokes(scene::Graph& g, const render::MeshDraw& d, const glm::dmat4& world, const geo::ink::StrokeOptions& o,
                                           const glm::dvec3& eye, bool ortho, const glm::dvec3& viewDir);

/** Appends the entries' strokes, as ribbons facing the camera, to s.inkStrokes and s.inkHidden. pixels is the view's size. */
LILA_UI_API void build(render::FrameState& s, scene::Graph& g, const std::vector<Entry>& entries, glm::vec2 pixels);
} // namespace lila::ui::inkStrokes
