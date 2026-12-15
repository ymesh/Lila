#pragma once

#include "mayacompat/MayaCompat.h"
#include "scene/Graph.h"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/**
 * Lila's scene as Maya scripts see it. A Lila mesh, curve, camera, light, locator or image plane is one node where Maya has
 * a transform and a shape: an Obj names either side. A node tagged shape-only is just a shape, the child of its Lila parent,
 * which is how extra shapes under one transform and parent -shape work. Internal to src/mayacompat.
 */
namespace lila::mayacompat
{
using scene::Graph;
using scene::kNoNode;
using scene::Node;
using scene::NodeId;
using scene::PlugRef;
using scene::PlugType;
using scene::PlugValue;

struct Obj
{
    NodeId id = kNoNode;
    /** The shape side of a node that is both a transform and a shape, or a shape-only node. */
    bool shape = false;
    /** An index into builtins(): nodes every Maya scene has and Lila's doesn't. */
    int builtin = -1;

    bool valid() const { return id != kNoNode || builtin >= 0; }
    bool operator==(const Obj&) const = default;
    auto operator<=>(const Obj&) const = default;
};

inline Graph& graph() { return Graph::current(); }

/** Nodes every Maya scene has (time1, persp, initialShadingGroup ...) with their types. */
struct Builtin
{
    const char* name;
    const char* type;
    bool dag;
};
const std::vector<Builtin>& builtins();

/** One of Maya's default cameras: persp is the viewport's perspective camera, top, front and side stand still. */
struct DefaultCamera
{
    glm::dvec3 translate{0.0};
    glm::dvec3 rotate{0.0};
    double centerOfInterest = 0.0;
    double focalLength = 35.0;
    bool orthographic = false;
    glm::dmat4 matrix() const;
};
/** name: persp, top, front or side, or one of their shapes. */
std::optional<DefaultCamera> defaultCamera(std::string_view name);
/** Moves the viewport's perspective camera, which persp stands for. */
void placePersp(const glm::dvec3& translate, const glm::dvec3& rotate, double centerOfInterest);

// Compat data kept on nodes as JSON in a hidden user attr: shape names, Maya types, the Maya side of added attributes.
const json& meta(NodeId id);
void setMeta(NodeId id, const std::string& key, json value);

bool isShapeOnly(const Node& n);
/** The node has a shape side beside its transform (or is one). */
bool bearsShape(const Node& n);
/** A node the layer made to stand in for a Maya plug Lila has no equivalent of (worldInverseMatrix ...); scripts never see it. */
bool isHelper(NodeId id);

/** Maya's name of what a name resolves to; wildcards match, everything else finds exact short names or paths. */
std::vector<Obj> findObjects(std::string_view name);
/** The one object the name means. Throws as Maya does when there is none or more than one. */
Obj object(std::string_view name);
std::optional<Obj> tryObject(std::string_view name);

/** The shortest unique Maya name, or the |full|path. */
std::string nameOf(const Obj& o, bool full = false);
/** The last path segment. */
std::string shortName(const Obj& o);
/** "pCube1" names its shape "pCubeShape1". */
std::string defaultShapeName(std::string_view transform);
std::string shapeName(NodeId id);

std::string typeOf(const Obj& o);
/** Maya's type hierarchy for a type, root first, itself last. */
std::vector<std::string> inheritedTypes(const std::string& mayaType);
bool isOfType(const Obj& o, const std::string& mayaType);
/** A lattice's points along s, t and u, read from the ffd it drives; nothing for anything but a lattice. */
std::optional<std::array<int, 3>> latticeDivisions(const Obj& o);
/** The point indices a lattice's pt[s][t][u] names (each index a number, a:b or *); nothing when it names no lattice points. */
std::optional<std::vector<int64_t>> latticePoints(const Obj& o, std::string_view part);
/** The Lila type createNode makes for a Maya type, "" when there is none. */
std::string lilaTypeFor(const std::string& mayaType);
/** Every Maya type createNode and shadingNode can make. */
std::vector<std::string> creatableTypes();
bool isDag(const Obj& o);

std::optional<Obj> parentOf(const Obj& o);
/** Shapes first, then child transforms, then constraints. */
std::vector<Obj> childrenOf(const Obj& o);
std::vector<Obj> shapesOf(const Obj& o);
std::vector<Obj> rootObjects();
/** Every object, shapes after their transforms, helpers left out. */
std::vector<Obj> allObjects();
/** The DAG depth first. */
void walk(const Obj& o, const std::function<void(const Obj&)>& visit);

/** Gives a combined node's shape a node of its own: the node becomes a shape-only child of a new transform taking its place. */
NodeId splitShape(NodeId id);
/** The object a handle taken before a split means now: the transform side follows to the new transform. */
Obj redirected(const Obj& o);

/** The objects args name, or the selection. Throws Maya's "No object matches name" for a missing one. */
std::vector<Obj> objects(const std::vector<std::string>& names, bool orSelection = true);
std::vector<Obj> selectedObjects();
/** Makes these the selection. Selected components go with what was selected before, unless keepComponents. */
void selectObjects(const std::vector<Obj>& objs, bool keepComponents = false);
/** Component strings selected, "pCube1.vtx[0:3]". */
std::vector<std::string> selectedComponents();

/** "node.part" split at the first dot: {"node", "part"}; part is empty without one. */
std::pair<std::string, std::string> splitPlug(std::string_view path);
/** "pCube1.vtx[0:3]" and the like: the component kind ("vtx", "e", "f", "map", "cv", ...), or "" for an attribute. */
std::string componentKind(std::string_view part);

/** *, ? and [abc] as ls matches them. */
bool globMatch(std::string_view pattern, std::string_view text);

NodeId makeNode(const std::string& lilaType, const std::string& name, NodeId parent = kNoNode);
NodeId makeHelper(const std::string& lilaType, const std::string& name, const std::string& role, NodeId owner);

/** Called with each node a script's delete is about to remove, while it is still there. */
std::function<void(NodeId)>& beforeDelete();

/** A line in the script editor, as Maya prints "# Warning: ...". */
void printWarning(const std::string& text);
/** The same warning once a session. */
void warnOnce(const std::string& text);
} // namespace lila::mayacompat
