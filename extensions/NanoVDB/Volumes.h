#pragma once

#include <lila/Extension.h>
#include <lila/GeometryNodes.h>
#include <lila/Graph.h>

namespace nanovdbext
{
/** The geometry-nodes volume a target shows: a gn modifier's, or the top one on a mesh's stack that made one. */
std::shared_ptr<const lila::gn::Volume> volumeOf(lila::scene::Graph& g, lila::scene::Node& target);

/** A path with its run of # (or $F4) replaced by the padded frame; any other path unchanged. */
inline std::string framePath(std::string path, int64_t frame)
{
    size_t at = path.find('#'), length = 0, width = 1;
    if (at != std::string::npos)
    {
        const size_t stop = path.find_first_not_of('#', at);
        width = length = (stop == std::string::npos ? path.size() : stop) - at;
    }
    else if ((at = path.find("$F")) != std::string::npos)
    {
        const bool digit = at + 2 < path.size() && path[at + 2] >= '0' && path[at + 2] <= '9';
        length = digit ? 3 : 2;
        width = digit ? size_t(path[at + 2] - '0') : 1;
    }
    else
        return path;
    std::string number = std::to_string(frame);
    if (number.size() < width)
        number.insert(0, width - number.size(), '0');
    return path.replace(at, length, number);
}

lila::gn::NodeDecl readVdbNode();
/** exportVDB. */
void registerVdbCommands(lila::ext::Context& ctx);
} // namespace nanovdbext
