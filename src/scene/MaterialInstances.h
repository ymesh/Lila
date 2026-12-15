#pragma once

#include "core/Export.h"

#include "scene/Node.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lila::scene
{
class Graph;

/**
 * Materials made from other materials. An instance follows its parent in every input it doesn't override, live and through
 * any number of levels: the parent's instanceOut drives the instance's parentMaterial, and evaluating the instance writes
 * the parent's values into its own inputs. Whoever reads a material's inputs after an evaluate() sees ordinary values.
 *
 * Setting an inherited input overrides it, and so does a connection into it. Deleting the parent leaves the instance as it
 * looked, as a material of its own.
 */
namespace materials
{
/** True for the inputs an instance can take from its parent: all but the list position, the identity and the link itself. */
LILA_SCENE_API bool inheritable(int attr);
/** The material an instance follows, or null. */
LILA_SCENE_API Node* parentOf(const Graph& g, const Node& material);
/** The materials made from this one, by name. deep also lists theirs, parents first. */
LILA_SCENE_API std::vector<Node*> instancesOf(const Graph& g, const Node& material, bool deep = false);
/** True when the input follows the parent: the material has one, and the input is neither overridden nor driven. */
LILA_SCENE_API bool inherits(const Graph& g, const Node& material, int attr);
/** The inputs an instance overrides, by name, in attribute order. Empty for a material without a parent. */
LILA_SCENE_API std::vector<std::string> overrides(const Graph& g, const Node& material);

/** The reason id can't follow parent; empty when it can. */
LILA_SCENE_API std::string parentProblem(const Graph& g, NodeId id, NodeId parent);
enum class Look
{
    /** A material without a parent keeps its look; an instance keeps the inputs it overrides. */
    Default,
    /** Overrides whatever differs from the new parent. */
    Keep,
    /** Overrides nothing. */
    Inherit,
};
/** Makes the material an instance of parent. Throws CommandError with parentProblem. Undoable. */
LILA_SCENE_API void setParent(Graph& g, NodeId id, NodeId parent, Look look = Look::Default);
/** Drops the parent; the material keeps every value it has. Undoable. */
LILA_SCENE_API void clearParent(Graph& g, NodeId id);
/** Overrides an input with the value it has, or lets it follow the parent again. Undoable. */
LILA_SCENE_API void setOverride(Graph& g, NodeId id, int attr, bool on);
/** A new instance of parent, named after it (MI_Rock for M_Rock) when name is empty. Undoable. */
LILA_SCENE_API Node* createInstance(Graph& g, NodeId parent, std::string_view name = {});

/** Says which instances lose their parent. */
void beforeDelete(Graph& g, const std::vector<NodeId>& doomed);
/** Brings an instance's inherited values up to date, on the main thread. */
LILA_SCENE_API void refreshInherited(Graph& g, const Node& material);
std::string newMaterialId();
void instanceAttrs(std::vector<AttrDef>& a);
std::unique_ptr<Node> createMaterialNode();
/** createMaterialInstance, duplicateMaterial, setMaterialParent, setMaterialOverride, listMaterialInstances, makeMaterialUnique. */
void registerInstanceCommands();
} // namespace materials
} // namespace lila::scene
