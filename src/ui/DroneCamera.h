#pragma once

#include "core/Export.h"

#include <QRectF>

#include <functional>

class QMouseEvent;
class QWheelEvent;

namespace lila::ui
{
class OverlayPainter;
class ViewportWidget;

/**
 * Drone Camera: a view-only fly mode for moving through large scenes, with Unreal's viewport fly keys and mouse. WASD,
 * the arrows or the number pad move, E/Q rise and fall, Z/C zoom while held, R/F change speed, Esc leaves. Mouse as in
 * Unreal: left drag moves along the ground and turns, right drag looks, middle (or left with right) drag pans, the wheel
 * moves forward and right drag with the wheel changes speed. With editKeys, or when the active tool edits while flying
 * (ViewportTool::editsWhileFlying), the left button and keys stay the selection's and the tool's, and the flight needs
 * the right button. Alt with the mouse still tumbles, tracks and dollies. The whole flight is one camera undo
 * step.
 */
namespace drone
{
LILA_UI_API bool active(const ViewportWidget* view);
/** Starts flying in view, switching an orthographic or look-through view to perspective first (and saying so). */
LILA_UI_API void enter(ViewportWidget* view);
LILA_UI_API void leave(ViewportWidget* view);
/**
 * On or off. Run from a key, a tap toggles and holding the key flies only while it is down; a key bound to it is shown
 * in the view's banner.
 */
LILA_UI_API void toggle(ViewportWidget* view);
/** Whether the active view flies. */
LILA_UI_API bool activeViewFlying();
/**
 * Flies the active view or lands it. Turning on leaves an orthographic or look-through view as it is; true when the
 * active view flies afterwards.
 */
LILA_UI_API bool setActiveViewFlying(bool on);

/** Flight speed in cm per second, shared by every view and remembered between sessions. */
LILA_UI_API double speed();
LILA_UI_API void setSpeed(double cmPerSecond);
/**
 * Unreal's editor keys: selection, the transform tools and their W/E/R keys work while flying, and the keys fly only with
 * the right button held. Off, the keys fly on their own and nothing edits. Shared by every view, remembered between sessions.
 */
LILA_UI_API bool editKeys();
LILA_UI_API void setEditKeys(bool on);

/** Input the view hands over first while view is flying; true when the flight took it. */
bool mousePress(ViewportWidget* view, QMouseEvent* e);
bool mouseMove(ViewportWidget* view, QMouseEvent* e);
bool mouseRelease(ViewportWidget* view, QMouseEvent* e);
bool wheel(ViewportWidget* view, QWheelEvent* e);
/** The banner at the top of a flying view, with its close button, and a frame round the view; the banner's rect, empty when it isn't flying. */
QRectF draw(OverlayPainter& p, ViewportWidget* view);
/** Sets view's cursor while it flies; false when it isn't flying. */
bool applyCursor(ViewportWidget* view);

/** view.drone and the menu entries; active gives the view the action targets. */
LILA_UI_API void registerActions(std::function<ViewportWidget*()> active);
} // namespace drone
} // namespace lila::ui
