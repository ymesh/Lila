#pragma once

#include "core/Export.h"

#include <QImage>
#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace lila::ui::capture
{
/** What an offscreen capture shows. The scene itself is never changed, nor is any viewport's camera. */
struct Options
{
    /**
     * "active" (the focused viewport's camera, or three-quarter without one), "persp" (the same as three-quarter), "three-quarter",
     * "front", "back", "left", "right", "side" (right), "top" or "bottom". yaw/pitch (degrees) override the angle for a
     * perspective view: yaw 0 looks at the front (down -Z), 90 from the right, pitch negative looks down.
     */
    std::string view = "active";
    /** A scene camera to look through instead of view: its framing as it is, without yaw, pitch or refitting. */
    std::string lookThrough;
    std::optional<double> yaw, pitch;
    int width = 512;
    int height = 512;
    std::string display = "wireOnShaded"; // "shaded", "wireframe" or "wireOnShaded"
    bool isolate = false;        // only the selected objects (and their children)
    std::vector<std::string> objects; // only these objects and their children, framed, whatever is selected
    bool frameSelection = false; // frame the selection rather than everything shown
    bool frame = true;           // fit the subject in view; the active view refits only with isolate or frameSelection
    bool grid = true;            // ground grid, perspective views only
    bool showSelection = true;   // tint selected faces, edges and vertices
    bool label = true;           // view name in the corner (GUI only: text needs the font system)
    bool overlays = false;       // what the viewport draws over the scene: locators, net lines and knots, extension drawers (GUI only)
    bool hud = false;            // the heads-up readouts the view shows, with the cursor at the centre, and the Drone Camera banner (GUI only)
    std::optional<bool> ambientOcclusion; // overrides the viewport's ambient occlusion pref
    int samples = 1; // jittered frames averaged into the image (temporal antialiasing), for supersampled stills
};

struct Timing
{
    double gpuMs = 0.0;
    double aoMs = 0.0;
    double cpuMs = 0.0; // render thread recording
    double aoCpuMs = 0.0;
    /** The optional post passes' GPU time (reflections, lens flares, depth of field, motion blur); 0 when they did not run. */
    double reflectionMs = 0.0, flareMs = 0.0, dofMs = 0.0, motionBlurMs = 0.0;
    int reflections = 0; // 0 environment only, 1 screen space, 2 ray traced
    std::string reflectionNote;
    std::string linesNote;
};

/**
 * Renders one view. Starts the renderer if it is not running (batch mode). Throws std::runtime_error. timing receives
 * the GPU time where the device has timestamps: the median of `repeat` draws of the same frame.
 */
LILA_UI_API QImage render(const Options& o, Timing* timing = nullptr, int repeat = 1);

/** count views around the up axis (from the front, turning toward the right) tiled into one image, row by row. */
LILA_UI_API QImage turntable(Options o, int count, double pitch, int columns, std::vector<std::string>* labels = nullptr, double startYaw = 0.0);

/** Several named views tiled into one image, row by row (front, right, top, three-quarter by default). */
LILA_UI_API QImage sheet(Options o, const std::vector<std::string>& views, int columns);

/** Images tiled into one, columns per row. */
LILA_UI_API QImage tile(const std::vector<QImage>& images, int columns);
/** An MCP content array: the image as a PNG block, then the caption as text. */
LILA_UI_API nlohmann::json imageResult(const QImage& img, const std::string& caption);

/** PNG file contents. */
LILA_UI_API std::string png(const QImage& image);

/** captureView / captureTurntable commands (write PNG files) and the MCP image tools. */
LILA_UI_API void registerCommands();
LILA_UI_API void registerMcpTools();
} // namespace lila::ui::capture
