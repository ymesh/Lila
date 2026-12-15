#pragma once

#include "core/Export.h"
#include "scene/Plug.h"

class QWidget;

namespace lila::ui
{
class CodeEdit;

/**
 * The code box of a pythonExpression node: Python highlighting, and completion of what its code can see, its ports, time,
 * state and the maths in scope. Shows the code but leaves applying it to the caller. showError adds the node's error
 * under the box, refreshed each time the code is applied, for panels that don't list the error attribute.
 */
LILA_UI_API CodeEdit* expressionCodeEdit(QWidget* parent, scene::NodeId node, bool showError);
} // namespace lila::ui
