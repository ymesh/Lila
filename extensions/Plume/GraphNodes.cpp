// The nodes of a Plume graph, and the graphs the toolkit starts one from.

#include "Program.h"

#include <lila/GeometryNodes.h>

#include <stdexcept>

using namespace lila;

namespace plume
{
namespace
{
gn::SocketDecl numberSocket(const char* id, double value, const char* doc = "", std::optional<double> min = {}, std::optional<double> max = {})
{
    return {.id = id, .type = gn::SocketType::Float, .defaultValue = value, .field = true, .doc = doc, .min = min, .max = max};
}
gn::SocketDecl vector(const char* id, json value, const char* doc = "") { return {.id = id, .type = gn::SocketType::Vector, .defaultValue = std::move(value), .field = true, .doc = doc}; }
gn::SocketDecl position(const char* doc = "Domain space, cm. Uses the voxel's position when unconnected.")
{
    return {.id = "position", .type = gn::SocketType::Vector, .defaultValue = nullptr, .field = true, .implicit = gn::Implicit::Position, .doc = doc};
}
gn::SocketDecl out(const char* id, gn::SocketType type, const char* doc = "") { return {.id = id, .type = type, .field = true, .doc = doc}; }
gn::PropDecl prop(const char* id, std::vector<std::string> options, const char* value, const char* doc = "") { return {id, std::move(options), value, doc}; }

const json kZero = json::array({0, 0, 0});
const std::vector<std::string> kStages = {"emit", "advect", "burn", "forces", "dissipate"};
constexpr const char* kStageDoc = "When in the step it runs. It can run after emitting, after the flow moves the gas, after burning, with the forces or at the end.";

void add(ext::Context& ctx, gn::NodeDecl d)
{
    d.category = "Plume";
    d.exec = [](gn::ExecContext& c) { throw gn::ExecError(c.node.name + ": Plume nodes run in a Plume domain's graph"); };
    gn::registerDecl(ctx, std::move(d));
}
} // namespace

void registerGraphNodes(ext::Context& ctx)
{
    add(ctx, {.type = "PlumeFields",
              .label = "Plume Fields",
              .doc = "The gas at each voxel, as it was when the stage began. Age is seconds since the simulation started.",
              .sockets = {.outputs = {out("density", gn::SocketType::Float), out("temperature", gn::SocketType::Float), out("fuel", gn::SocketType::Float), out("flame", gn::SocketType::Float), out("velocity", gn::SocketType::Vector, "cm/s."),
                                      out("speed", gn::SocketType::Float, "cm/s."), out("position", gn::SocketType::Vector, "Domain space, cm."), out("age", gn::SocketType::Float, "Seconds.")}}});
    add(ctx, {.type = "PlumeCustomGrid",
              .label = "Plume Custom Grid",
              .doc = "A grid of your own, written by Plume Set or a wrangle. A graph holds up to four.",
              .props = {prop("name", {}, "dust", "Grid name.")},
              .sockets = {.outputs = {out("value", gn::SocketType::Float)}}});
    add(ctx, {.type = "PlumeSample",
              .label = "Plume Sample",
              .doc = "A grid somewhere else: its value and gradient at a position, and the flow's velocity and curl there.",
              .props = {prop("grid", {"density", "temperature", "fuel", "flame", "custom"}, "density"), prop("name", {}, "dust", "The custom grid.")},
              .sockets = {.inputs = {position()}, .outputs = {out("value", gn::SocketType::Float), out("gradient", gn::SocketType::Vector, "Per cm."), out("velocity", gn::SocketType::Vector), out("curl", gn::SocketType::Vector)}}});
    add(ctx, {.type = "PlumeShape",
              .label = "Plume Shape",
              .doc = "A soft mask: 1 inside, 0 outside. Wire Plume Object's position in to move it with an object.",
              .props = {prop("shape", {"sphere", "box", "cylinder"}, "sphere")},
              .dynamicSockets =
                  [](const gn::Group&, const gn::GNode& n) {
                      const std::string kind = gn::findDecl("PlumeShape")->propValue(n, "shape");
                      gn::Sockets s;
                      s.inputs = {position(), vector("center", json::array({0, 20, 0}), "cm.")};
                      if (kind == "box")
                          s.inputs.push_back(vector("size", json::array({40, 40, 40}), "cm."));
                      else
                          s.inputs.push_back(numberSocket("radius", 20.0, "cm.", 0.0));
                      if (kind == "cylinder")
                          s.inputs.push_back(numberSocket("height", 40.0, "cm.", 0.0));
                      s.inputs.push_back(numberSocket("softness", 5.0, "Width of its edge, cm.", 0.0));
                      s.outputs = {out("mask", gn::SocketType::Float), out("distance", gn::SocketType::Float, "Signed, cm.")};
                      return s;
                  }});
    add(ctx, {.type = "PlumeObject",
              .label = "Plume Object",
              .doc = "A scene object's space: positions seen from it, following its animation.",
              .props = {prop("object", {}, "", "The object.")},
              .sockets = {.inputs = {position()}, .outputs = {out("position", gn::SocketType::Vector, "In the object's space."), out("center", gn::SocketType::Vector, "The object, in domain space.")}}});
    add(ctx, {.type = "PlumeMesh",
              .label = "Plume Mesh",
              .doc = "A soft mask of a closed mesh: 1 inside, 0 outside, following its animation. A graph holds up to four meshes.",
              .props = {prop("mesh", {}, "", "The mesh.")},
              .sockets = {.inputs = {position(), numberSocket("softness", 5.0, "Width of its edge, cm.", 0.0)},
                          .outputs = {out("mask", gn::SocketType::Float), out("distance", gn::SocketType::Float, "Signed, cm. Capped eight voxels from the surface.")}}});
    add(ctx, {.type = "PlumeCurve",
              .label = "Plume Curve",
              .doc = "Remaps 0 to 1 through a curve. Divide Age by a lifetime first for a curve over life.",
              .props = {prop("points", {}, "0 0, 0.2 1, 1 0", "x y pairs from 0 to 1."), prop("interpolation", {"linear", "smooth"}, "smooth")},
              .sockets = {.inputs = {numberSocket("value", 0.0)}, .outputs = {out("value", gn::SocketType::Float)}}});
    add(ctx, {.type = "PlumeCurlNoise",
              .label = "Plume Curl Noise",
              .doc = "Swirling noise that stirs without making gas.",
              .sockets = {.inputs = {position(), numberSocket("scale", 0.04, "Swirls per cm."), numberSocket("speed", 0.5, "Change per second.")}, .outputs = {out("vector", gn::SocketType::Vector)}}});
    add(ctx, {.type = "PlumeSource",
              .label = "Plume Source",
              .doc = "Puts smoke, heat and fuel where the mask is, and can set the gas moving.",
              .props = {prop("mode", {"set", "add"}, "set", "Set raises the gas to the values. Add pours them in per second."),
                        prop("useVelocity", {"false", "true"}, "false", "Pull the gas to the velocity too.")},
              .dynamicSockets =
                  [](const gn::Group&, const gn::GNode& n) {
                      gn::Sockets s;
                      s.inputs = {numberSocket("mask", 1.0), numberSocket("smoke", 1.0), numberSocket("temperature", 1.0), numberSocket("fuel", 0.0)};
                      if (gn::findDecl("PlumeSource")->propValue(n, "useVelocity") == "true")
                          s.inputs.push_back(vector("velocity", kZero, "Domain space, cm/s."));
                      return s;
                  }});
    add(ctx, {.type = "PlumeForceField",
              .label = "Plume Force",
              .doc = "Accelerates the gas where the mask is.",
              .sockets = {.inputs = {numberSocket("mask", 1.0), vector("acceleration", json::array({0, 100, 0}), "Domain space, cm/s^2.")}}});
    add(ctx, {.type = "PlumeSolid",
              .label = "Plume Solid",
              .doc = "Solid where the mask is at least a half.",
              .sockets = {.inputs = {numberSocket("mask", 0.0)}}});
    add(ctx, {.type = "PlumeSet",
              .label = "Plume Set",
              .doc = "Writes a grid at a point in the step: set it, add to it per second, or multiply it.",
              .props = {prop("stage", kStages, "dissipate", kStageDoc), prop("grid", {"density", "temperature", "fuel", "flame", "velocity", "custom"}, "density"),
                        prop("operation", {"set", "add", "multiply"}, "multiply"), prop("name", {}, "dust", "The custom grid."),
                        prop("carried", {"true", "false"}, "true", "A custom grid moves with the flow.")},
              .dynamicSockets =
                  [](const gn::Group&, const gn::GNode& n) {
                      gn::Sockets s;
                      s.inputs = {numberSocket("mask", 1.0)};
                      if (gn::findDecl("PlumeSet")->propValue(n, "grid") == "velocity")
                          s.inputs.push_back(vector("vector", json::array({1, 1, 1}), "cm/s, or the factor."));
                      else
                          s.inputs.push_back(numberSocket("value", 1.0));
                      return s;
                  }});
    add(ctx, {.type = "PlumeWrangle",
              .label = "Plume Wrangle",
              .doc = "Slang run at every voxel. It can read and write grids by name (density, temperature, fuel, flame, velocity and custom). "
                     "It can also read position, a, b, vec, time, frame and dt. pAt(0, p) samples the scalars, pAt(1, p).xyz the velocity.",
              .props = {prop("stage", kStages, "forces", kStageDoc), {"code", {}, "velocity.y += 50.0 * temperature * dt;", "Slang statements.", "code"}},
              .sockets = {.inputs = {numberSocket("a", 0.0), numberSocket("b", 0.0), vector("vector", kZero)}}});
}

gn::Group starterGraph(const std::string& name)
{
    gn::Group g;
    g.name = name;
    auto node = [&](const char* id, const char* type, double x, double y, json values = json::object()) {
        gn::GNode n;
        n.name = id;
        n.type = type;
        n.position = {x, y};
        n.values = std::move(values);
        g.nodes.push_back(std::move(n));
    };
    // A ball of smoke broken up by noise, stirred where it is hot: every part an effect needs, ready to change.
    node("Shape", "PlumeShape", -500, 0, {{"radius", 15.0}, {"center", {0, 15, 0}}});
    node("Noise", "NoiseTexture", -500, 260, {{"scale", 0.08}});
    node("Breakup", "Math", -240, 0, {{"operation", "multiply"}});
    node("Source", "PlumeSource", 20, 0);
    node("Fields", "PlumeFields", -500, 520);
    node("Curl", "PlumeCurlNoise", -240, 380);
    node("Strength", "VectorMath", 20, 380, {{"operation", "scale"}, {"scale", 60.0}});
    node("Stir", "PlumeForceField", 280, 380);
    // Exposed inputs come in here; a group without an output reads as unfinished in the Node Editor.
    node("GroupInput", "GroupInput", -760, 0);
    node("GroupOutput", "GroupOutput", 540, 0);
    g.inputs.push_back({.name = "geometry", .type = gn::SocketType::Geometry});
    g.outputs.push_back({.name = "geometry", .type = gn::SocketType::Geometry});
    g.links = {{"Shape", "mask", "Breakup", "a"}, {"Noise", "fac", "Breakup", "b"}, {"Breakup", "value", "Source", "mask"},
               {"Curl", "vector", "Strength", "a"}, {"Strength", "vector", "Stir", "acceleration"}, {"Fields", "temperature", "Stir", "mask"}, {"GroupInput", "geometry", "GroupOutput", "geometry"}};
    return g;
}
} // namespace plume
