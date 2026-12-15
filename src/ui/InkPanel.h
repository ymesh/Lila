#pragma once

#include "core/Export.h"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <functional>
#include <string>

class QHBoxLayout;
class QToolButton;
class QWidget;

/** The Ink panel: Ink on or off, the plain outline's or each Line Set's width and colour, and its commands. */
namespace lila::ui::inkPanel
{
inline constexpr const char* kDock = "ink";

/** A colour swatch that opens the colour picker; changed gets each edit, linear. */
LILA_UI_API QToolButton* swatch(QWidget* parent, glm::dvec3 linear, std::function<void(const glm::dvec3&)> changed);

/** Sets an attribute through setAttr, so the edit undoes; a failure goes to the log. */
LILA_UI_API void setAttr(const std::string& plug, const nlohmann::json& value);

/** The plain outline's width, its units (cm or pixels) and colour, added to row: what Ink draws with no Line Set. */
LILA_UI_API void addPlainOutline(QHBoxLayout* row, QWidget* parent);

LILA_UI_API void registerPanel();
} // namespace lila::ui::inkPanel
