#pragma once

#include "mayacompat/Scene.h"

#include <optional>
#include <string>
#include <vector>

namespace lila::curve
{
struct Spline;
}

/** Maya attributes over Lila plugs. Internal to src/mayacompat. */
namespace lila::mayacompat
{
enum class AttrKind : uint8_t
{
    Lila,     // an attr of the Lila node, or one component of it
    Extra,    // Maya's, kept as a hidden user attr made when first set
    Derived,  // computed: inverse matrices, bounding box, outColor
    Message,  // the node's own message
    Link,     // an added message attribute: holds references, no values
    Compound, // a name over its children
};

struct AttrInfo
{
    std::string name;
    std::string shortName;
    std::string type; // as getAttr -type gives it: "doubleLinear", "double3", "TdataCompound" ...
    std::string parent;
    std::vector<std::string> children;
    AttrKind kind = AttrKind::Lila;
    int attr = -1;
    int comp = -1;
    bool multi = false;
    bool user = false;
    bool keyable = false;
    bool channelBox = false;
    bool hidden = false;
    bool readable = true;
    bool writable = true;
    json def;
    /** The node holding the value when it isn't the object itself (a blendShape weight lives on its target). */
    NodeId holder = kNoNode;
    /** For a skinCluster's per-influence multis (matrix, bindPreMatrix, lockWeights): the attr on the influence node. */
    int influenceAttr = -1;
    /** For a skinCluster's weightList[v].weights: the vertex v. */
    int outer = -1;
    std::vector<std::string> enumNames;
};

/** One Maya plug: an object, an attribute, and the element index when it has one. */
struct Plug
{
    Obj obj;
    AttrInfo info;
    int element = -1;

    /** The Lila plug behind it; invalid for anything but Lila kinds and extras already made. */
    PlugRef ref() const;
};

/** A reference a Link attribute holds: the node, and which of its plugs the script connected. Kind "mayaLink". */
struct LinkData;

/** Whether an object is a skinCluster, and whether a plug is its weightList[v].weights[i]. */
bool isSkinCluster(const Obj& o);
bool isSkinWeights(const Plug& p);
/** The vertices of a skinCluster's weightList, or the influences with weight at weightList[v].weights. */
std::vector<int> skinWeightIndices(const Plug& p);

std::vector<AttrInfo> attrsOf(const Obj& o);
std::optional<AttrInfo> findAttr(const Obj& o, std::string_view name);
/** "node.attr", "node.t.tx", "node.input3D[0].input3Dx". Throws Maya's errors. Components (vtx, cv) are not plugs. */
Plug plug(std::string_view path);
std::optional<Plug> tryPlug(std::string_view path);
Plug childPlug(const Plug& p, const std::string& child);
std::string plugName(const Plug& p, bool full = false);
/** The attribute part of plugName. */
std::string attrPath(const Plug& p);

json getValue(const Plug& p);
void setValue(const Plug& p, const json& value);
/** The plug behind it, made first when it is an extra not set yet. */
PlugRef ensureRef(const Plug& p);

std::string connectPlugs(const Plug& src, const Plug& dst, bool force);
/** False when they weren't connected. */
bool disconnectPlugs(const Plug& src, const Plug& dst);
std::optional<Plug> sourceOf(const Plug& p);
/** Whether a channel driven from src still takes a set value until the time changes: src is a time-driven animation curve. */
bool posable(const Obj& src);
std::vector<Plug> destinationsOf(const Plug& p);

struct Connection
{
    Plug src;
    Plug dst;
};
/** Every connection into (or out of) an object, helpers seen through. */
std::vector<Connection> incomingOf(const Obj& o);
std::vector<Connection> outgoingOf(const Obj& o);

/** After a reparent: helpers standing for the object's parent matrices follow its new parent. */
void refreshParentHelpers(NodeId id);

bool isLocked(const Plug& p);
void setLocked(const Plug& p, bool locked);
/** Per node overrides of keyable and channelBox, which Lila keeps on the attribute's type. */
void setShown(const Plug& p, std::optional<bool> keyable, std::optional<bool> channelBox);

/** A spline's knots as Maya stores them: no repeated end knots, a periodic curve's continued past its period. */
std::vector<double> mayaKnots(const curve::Spline& s);

/** A follicle on a mesh is a locator whose shape's plugs a surfacePin helper holds. Makes that helper for a new follicle. */
NodeId makeFolliclePin(const Obj& follicle);
/** The surfacePin behind a follicle, or kNoNode. */
NodeId folliclePin(NodeId follicle);

void registerPlugKinds();
} // namespace lila::mayacompat
