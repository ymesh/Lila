#include "io/ReferenceReaders.h"

#include "blend/Blend.h"
#include "collada/Collada.h"
#include "core/Progress.h"
#include "fbx/Fbx.h"
#include "gltf/Gltf.h"
#include "scene/MeshFiles.h"

#include <stdexcept>

namespace lila::io::readers
{
namespace fs = std::filesystem;
using scene::Graph;

namespace
{
/** Importers report a cancel as a failed result. */
template <class Result>
void finish(const Result& r, std::vector<std::string>& warnings)
{
    progress::checkCancel();
    if (!r.ok)
        throw std::runtime_error(r.error);
    warnings.insert(warnings.end(), r.warnings.begin(), r.warnings.end());
    for (const std::string& s : r.skipped)
        warnings.push_back("not read: " + s);
}
} // namespace

void fbx(Graph& g, const fs::path& path, std::vector<std::string>& warnings)
{
    lila::fbx::ImportOptions o;
    o.setPlayback = false;
    o.georeference = false;
    finish(lila::fbx::importFbx(g, path, o), warnings);
}

void gltf(Graph& g, const fs::path& path, std::vector<std::string>& warnings)
{
    lila::gltf::ImportOptions o;
    o.setPlayback = false;
    o.georeference = false;
    o.keepNewerImages = true;
    const lila::gltf::ImportResult r = lila::gltf::importGltf(g, path, o);
    finish(r, warnings);
    warnings.insert(warnings.end(), r.errors.begin(), r.errors.end());
}

void collada(Graph& g, const fs::path& path, std::vector<std::string>& warnings)
{
    lila::collada::ImportOptions o;
    o.setPlayback = false;
    finish(lila::collada::importCollada(g, path, o), warnings);
}

void blend(Graph& g, const fs::path& path, std::vector<std::string>& warnings)
{
    lila::blend::ImportOptions o;
    o.setPlayback = false;
    o.keepNewerImages = true;
    finish(lila::blend::importBlend(g, path, o), warnings);
}

void obj(Graph& g, const fs::path& path, std::vector<std::string>& warnings) { scene::meshFiles::readObj(g, path, warnings); }
void stl(Graph& g, const fs::path& path, std::vector<std::string>& warnings) { scene::meshFiles::readStl(g, path, warnings); }
void ply(Graph& g, const fs::path& path, std::vector<std::string>& warnings) { scene::meshFiles::readPly(g, path, warnings); }
} // namespace lila::io::readers
