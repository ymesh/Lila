#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace lila::scene
{
class Graph;
}

/** FileTranslator::readInto for Lila's own formats: no georeferencing, playback range or selection changes. */
namespace lila::io::readers
{
void fbx(scene::Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
void gltf(scene::Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
void collada(scene::Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
void blend(scene::Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
void obj(scene::Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
void stl(scene::Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
void ply(scene::Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
} // namespace lila::io::readers
