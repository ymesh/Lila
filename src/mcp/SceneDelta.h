#pragma once

#include "scene/Plug.h"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <map>
#include <string>
#include <vector>

namespace lila::mcp
{
/**
 * The scene's DAG nodes and evaluated meshes before an agent's call, to report afterwards what the call changed. Holds
 * the old meshes alive (copy-on-write, so no copies) until it is gone.
 */
class SceneDelta
{
public:
    /** Snapshots the current graph. */
    SceneDelta();
    struct Report
    {
        /** "scene changes:" and a line each (added, removed, moved, renamed, edited meshes with their health); empty if nothing changed. */
        std::string text;
        /** The same as objects, for structuredContent. */
        nlohmann::json changes = nlohmann::json::array();
        /** Paths of every node added, removed, moved, renamed or edited, under their old and new names. */
        std::vector<std::string> touched;
    };
    Report report() const;

private:
    struct Entry
    {
        std::string name;
        std::string path;
        scene::NodeId parent = scene::kNoNode;
        bool mesh = false;
        bool lattice = false;
        scene::MeshPtr out;
        glm::dmat4 world{1.0};
    };
    static std::map<scene::NodeId, Entry> take();
    std::map<scene::NodeId, Entry> mBefore;
};
} // namespace lila::mcp
