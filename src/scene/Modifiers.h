#pragma once

#include "core/Export.h"

#include "scene/Node.h"

#include <functional>

namespace lila::geo
{
struct MeshRemap;
}

namespace lila::scene
{
class Graph;

/**
 * A non-destructive mesh modifier: inMesh in, outMesh out, keyable parameters. Modifiers chain between a mesh's
 * source (a generator or a stored base mesh) and the mesh node, so the stack is just DG history:
 *
 *   polyCube -> bevelModifier -> mirrorModifier -> Cube.inMesh
 */
class LILA_SCENE_API ModifierNode : public Node
{
public:
    using Apply = std::function<geo::Mesh(const geo::Mesh&, const Node&)>;

    void compute(const EvalContext& ctx) override;
    uint32_t traits() const override { return kModifier; }

    /** True while this modifier shows its input for editing: the cage becomes its input and it and later modifiers pass through. */
    virtual bool editingInput() const { return false; }

    /** Why the last evaluation failed (the input passed through), empty when it succeeded. Read after Graph::evaluate. */
    const std::string& error() const { return mError; }

    Apply apply;
    int inAttr = 0;
    int enabledAttr = 1;
    int outAttr = -1;

protected:
    std::string mError;
};

/** Holds a base mesh upstream of modifiers, so direct edits never disturb the stack. */
class LILA_SCENE_API MeshSourceNode : public Node
{
public:
    enum Attr
    {
        kMesh,
        kOutMesh,
    };
    void compute(const EvalContext& ctx) override;
};

namespace modifiers
{
/** Point layer marking a mesh that passes through the rest of its stack untouched (a modifier upstream is in edit mode). */
inline constexpr const char* kBypassLayer = "lila:editBypass";
LILA_SCENE_API bool bypassed(const MeshPtr& mesh);

LILA_SCENE_API bool isModifier(const Node& n);
/** n as a modifier, or null. */
inline ModifierNode* asModifier(Node* n) { return n && (n->traits() & Node::kModifier) ? static_cast<ModifierNode*>(n) : nullptr; }
inline const ModifierNode* asModifier(const Node* n) { return n && (n->traits() & Node::kModifier) ? static_cast<const ModifierNode*>(n) : nullptr; }

/** Modifiers feeding a mesh node, first applied first. */
LILA_SCENE_API std::vector<NodeId> stack(Graph& g, NodeId mesh);
/** The nodes that build a mesh: its modifiers, last applied first, then its generator. Empty for anything else. */
LILA_SCENE_API std::vector<NodeId> inputs(Graph& g, NodeId mesh);
/** Adds a modifier to the top of the mesh's stack with {param: value} set. On an instance it goes on the root's stack, which every member shares. */
LILA_SCENE_API NodeId add(Graph& g, NodeId mesh, const std::string& kind, const nlohmann::json& params);

/** True when a subdivision modifier comes after the modifier in its stack. */
LILA_SCENE_API bool feedsSubdivision(const ModifierNode& mod);

/**
 * The modifier's input as it runs: the first modifier of a stack feeding a subdivision adds geo::addFitSpacing's layers,
 * so a Fit Surface subdivision measures island borders bunched as the modifiers before it bunch the uvs. Holds
 * markedInput's marks too.
 */
LILA_SCENE_API MeshPtr stackInput(const ModifierNode& mod, const MeshPtr& in);

/** in with the components later modifiers in mod's stack stored marked on it, unless a modifier below already did. */
LILA_SCENE_API MeshPtr markedInput(const ModifierNode& mod, const MeshPtr& in);
/** markedInput on a mesh in place. */
LILA_SCENE_API void markPicks(const ModifierNode& mod, geo::Mesh& m);
/** mod's stored components changed: the modifiers of mesh's stack rerun to mark them. */
LILA_SCENE_API void remark(Graph& g, const Node& mod, NodeId mesh);

/** The storable plug holding the base mesh direct edits change. Bakes a procedural source into a stored one. */
LILA_SCENE_API PlugRef editPlug(Graph& g, NodeId mesh);

/** Whether editPlug would bake a procedural source (a generator, a garment) to give an edit somewhere to land. Read-only. */
LILA_SCENE_API bool editBakes(Graph& g, NodeId mesh);

/** The base mesh without modifiers (the cage), as components are picked and edited on it. Doesn't change the graph. */
LILA_SCENE_API MeshPtr cage(Graph& g, NodeId mesh);

/** The mesh's component selection, mode and object selection, for an edit mode to put back when it ends. */
LILA_SCENE_API json selectionSnapshot(Graph& g, NodeId mesh);
LILA_SCENE_API void restoreSelection(Graph& g, NodeId mesh, const json& snapshot);

/** Kinds addModifier can create ("bevel" for bevelModifier), from the type registry, so extension modifiers appear too. Sorted. */
LILA_SCENE_API std::vector<std::string> kinds();

/** What a kind ("bevel") does, from its node type's doc. Empty for an unknown or undocumented kind. */
LILA_SCENE_API std::string kindDoc(std::string_view kind);

/** What feeds the bottom of the stack: a generator, a meshSource, or kNoNode when the mesh stores its own base. */
LILA_SCENE_API NodeId stackSource(Graph& g, NodeId mesh);

/**
 * Wires a new, unlinked modifier into mesh's stack where `into` reads (the mesh's inMesh for the top, or a modifier's
 * input to go under it), as addModifier does: its create hook runs first, and a mesh storing its own base gets a
 * meshSource under the stack. Throws std::invalid_argument when mod is not a modifier.
 */
LILA_SCENE_API void insert(Graph& g, Node& mod, NodeId mesh, PlugRef into);

/** The mesh node at the top of a modifier's chain, kNoNode if it feeds none. */
LILA_SCENE_API NodeId meshOf(Graph& g, NodeId modifier);

/** Runs as addModifier creates a modifier of the type, before it is wired in, so it can take context such as the selected components. */
LILA_SCENE_API void setCreateHook(const std::string& type, std::function<void(Graph&, Node& modifier, NodeId mesh)> hook);

/**
 * A direct edit compacted the base mesh: modifiers' picks follow their edges and faces, onto every piece of a split one, and
 * go when the edit deleted theirs. Picks above other modifiers are traced through them by the base faces they come from, and
 * stay as they are where that can't tell. Records undo with the edit.
 */
LILA_SCENE_API void baseRemapped(Graph& g, NodeId mesh, const geo::MeshRemap& remap, const MeshPtr& before, const geo::Mesh& base);

/** Drops a modifier's picks that match nothing on its input. Returns how many went. */
LILA_SCENE_API int dropLostPicks(Graph& g, NodeId modifier);

/** The base mesh's points were transformed: modifiers that remember components by position follow them. Records undo with the edit. */
LILA_SCENE_API void baseTransformed(Graph& g, NodeId mesh, const glm::dmat4& m);

/** Whether a modifier is applied on export (its exportEnabled attr; true when the type has none). */
LILA_SCENE_API bool exportEnabled(const Node& modifier);

/** The mesh's modifiers that run in the viewport but not on export, or the other way round: with any, it is shown as another mesh than it exports. */
LILA_SCENE_API std::vector<NodeId> shownUnlikeExport(Graph& g, NodeId mesh);

/** The mesh as exporters should write it: outMesh, or the stack re-run without the modifiers turned off for export. */
LILA_SCENE_API MeshPtr exportMesh(Graph& g, NodeId mesh);

LILA_SCENE_API void registerTypes();
LILA_SCENE_API void registerCommands();
/** duplicateModifier, copyModifiers, pasteModifiers, applyAllModifiers, bakeModifierStack, modifierStack, showExportMesh (ModifierCommands.cpp). */
LILA_SCENE_API void registerStackCommands();
} // namespace modifiers
} // namespace lila::scene
