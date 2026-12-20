#include "scene/ObjectNotes.h"

#include "scene/Graph.h"
#include "scene/Node.h"

namespace lila::scene::objectNotes
{
std::string of(const Node& n)
{
    const int i = n.type().attrIndex(kAttr);
    if (i < 0)
        return {};
    const AttrDef& d = n.type().attrs[size_t(i)];
    if (!(d.flags & AttrUser) || (d.flags & AttrArray) || d.type != PlugType::String)
        return {};
    const std::string* s = std::get_if<std::string>(&n.value(i));
    return s ? *s : std::string();
}
} // namespace lila::scene::objectNotes
