// Plume Volume: a domain's simulated frame in geometry nodes.

#include "Plume.h"

#include <lila/GeometryNodes.h>
#include <lila/Graph.h>

using namespace lila;

namespace plume
{
void registerGnNodes(ext::Context& ctx)
{
    using Type = gn::SocketType;
    gn::registerDecl(
        ctx,
        {.type = "PlumeVolume",
         .label = "Plume Volume",
         .category = "Volume",
         .doc = "A frame of a Plume domain as a volume, in the domain's space. It reads simulated frames and baked files but never simulates. "
                "Wire Scene Time's frame into Frame to follow the timeline.",
         .sockets = {.inputs = {{.id = "domain", .type = Type::String, .defaultValue = "", .doc = "The Plume domain's name."},
                                {.id = "grid", .type = Type::String, .defaultValue = "density", .doc = "density, temperature, flame or velocity."},
                                {.id = "frame", .type = Type::Int, .defaultValue = 1, .doc = "The frame to read."}},
                     .outputs = {{.id = "volume", .type = Type::Geometry}}},
         .exec = [](gn::ExecContext& c) {
             const std::string name = c.s("domain"), grid = c.s("grid");
             gn::Geometry out;
             if (!name.empty())
             {
                 scene::Graph& g = scene::Graph::current();
                 const scene::Node* d = g.find(name);
                 if (!d || !isDomain(*d))
                     throw gn::ExecError(c.node.name + ": no Plume domain named '" + name + "'");
                 const int64_t frame = int64_t(c.i("frame"));
                 std::shared_ptr<const Frame> f = storedFrame(g, d->id(), frame);
                 if (!f)
                     throw gn::ExecError(c.node.name + ": frame " + std::to_string(frame) + " of " + name + " isn't simulated yet");
                 if (f->voxels() > 0)
                 {
                     gn::Volume v;
                     v.name = grid;
                     v.dims = f->size;
                     v.indexToWorld = f->cropToDomain();
                     if (grid == "velocity")
                         v.setVectors(f->velocity.empty() ? std::vector<glm::vec3>(f->voxels()) : f->decodeVelocity());
                     else if (grid == "density" || grid == "temperature" || grid == "flame")
                         v.values = f->decode(grid == "density" ? f->density : grid == "flame" ? f->flame : f->temperature);
                     else
                         throw gn::ExecError(c.node.name + ": grid is density, temperature, flame or velocity");
                     out.volume = std::make_shared<const gn::Volume>(std::move(v));
                 }
             }
             c.out("volume", gn::makeGeometry(std::move(out)));
         }});
}
} // namespace plume
