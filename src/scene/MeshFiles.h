#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace lila::scene
{
class Graph;

/** Mesh files read into any graph with their import command's defaults, without georeferencing. Throws on failure. */
namespace meshFiles
{
void readObj(Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
void readStl(Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
void readPly(Graph& g, const std::filesystem::path& path, std::vector<std::string>& warnings);
} // namespace meshFiles
} // namespace lila::scene
