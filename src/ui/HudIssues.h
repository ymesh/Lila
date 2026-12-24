#pragma once

#include "core/Export.h"

#include "retopo/Retopo.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"

#include <QRectF>

#include <memory>
#include <vector>

/** The HUD's Mesh Issues lines as controls: hovering one highlights the components it counts, clicking selects them. */
namespace lila::ui::hud
{
/** A Mesh Issues line as drawn, with the checks behind its count. */
struct IssueRow
{
    std::vector<retopo::MeshIssue> issues;
    QRectF rect;
};

/** What the checks found on one mesh. Ids are the cage's. */
struct IssueHits
{
    scene::NodeId node = scene::kNoNode;
    scene::MeshPtr mesh;
    std::shared_ptr<const retopo::MeshIssues> found;
};

/** The selected meshes the Mesh Issues readout checks: not lattices, nor meshes paged out to disk. */
std::vector<scene::Node*> checkedMeshes(scene::Graph& g);

/**
 * The components the issues cover on the checked meshes, searched again only for a mesh that changed. Large meshes are
 * searched on a worker thread: they are left out and pending is set until theirs is in.
 */
LILA_UI_API std::vector<IssueHits> findIssueHits(scene::Graph& g, const std::vector<retopo::MeshIssue>& issues, bool& pending);

/** Selects those components, in the mode that shows them, as Mesh > Select Mesh Issues does. Undoable. */
LILA_UI_API void selectIssueHits(scene::Graph& g, const std::vector<retopo::MeshIssue>& issues);
} // namespace lila::ui::hud
