#include "groom/HairUvs.h"

#include "geo/Attribute.h"
#include "geo/ColorSets.h"
#include "scene/AttrBuilders.h"
#include "scene/Modifiers.h"

#include <glm/gtc/constants.hpp>

#include <cmath>

namespace lila::groom
{
using namespace scene;
using namespace scene::attrdefs;

bool hairUvs(geo::Mesh& m, bool zUp)
{
    if (!geo::colors::has(m, "groomShell"))
        return false;
    const std::vector<glm::vec4> colors = geo::colors::pointColors(m, "groomShell");
    const glm::dvec3 centre = m.bounds().center();
    auto uv = m.cornerAttrs().getOrAdd<glm::vec2>(geo::attr::uvName(0));
    std::vector<geo::Index> corners;
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
    {
        if (!m.faceValid(f))
            continue;
        corners.clear();
        m.forEachFaceCorner(f, [&](geo::Index c) { corners.push_back(c); });
        float lo = 1.0f, hi = 0.0f;
        for (geo::Index c : corners)
        {
            const geo::Index p = m.cornerPoint(c);
            const glm::dvec3 d = m.position(p) - centre;
            const double around = zUp ? std::atan2(d.x, -d.y) : std::atan2(d.x, d.z);
            const float u = float(around / glm::two_pi<double>() + 0.5);
            uv[c] = glm::vec2(u, std::clamp(colors[p].r, 0.0f, 1.0f));
            lo = std::min(lo, u);
            hi = std::max(hi, u);
        }
        // A face across the cut at the back takes the near side's u past 1 instead of stretching round the head.
        if (hi - lo > 0.5f)
            for (geo::Index c : corners)
                if (uv[c].x < 0.5f)
                    uv[c].x += 1.0f;
    }
    return true;
}

void registerHairUvsModifier()
{
    if (types::find("hairUvsModifier"))
        return;
    NodeType t;
    t.name = "hairUvsModifier";
    t.icon = "feather";
    t.doc = "Hair UVs: uv0 with V from root to tip along the locks of a groom shell and U around the up axis, so hair "
            "textures and the toon hair band follow the locks.";
    t.ownAttrs = {
        {.name = "inMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrHidden},
        param("enabled", PlugType::Bool, true, "Turn the modifier off without removing it."),
        {.name = "exportEnabled", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrStorable,
         .doc = "Apply the modifier when exporting."},
        param("up", PlugType::Enum, int64_t(0), "The groom's up axis, which U runs around.", std::vector<std::string>{"y", "z"}),
        {.name = "outMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrOutput | AttrHidden},
    };
    const int out = int(t.ownAttrs.size()) - 1;
    t.create = [out] {
        auto n = std::make_unique<ModifierNode>();
        n->apply = [](const geo::Mesh& in, const Node& self) {
            geo::Mesh m = in;
            if (!hairUvs(m, self.as<int64_t>(self.type().attrIndex("up")) == 1))
                throw std::runtime_error("no groomShell colours: put it on a groom shell, or transfer the shell's colours first");
            return m;
        };
        n->outAttr = out;
        return n;
    };
    types::registerType(std::move(t));
}
} // namespace lila::groom
