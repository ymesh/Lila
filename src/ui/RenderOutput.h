#pragma once

#include "core/Export.h"

#include <glm/glm.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/ImageIO.h"

namespace lila::render
{
struct FrameState;
}

class QImage;

namespace lila::ui::renderOutput
{
/** One rendered picture's settings. Sizes of 0 take the scene's render resolution. */
struct Options
{
    std::string camera; // a camera node; empty uses the active view's camera
    int width = 0, height = 0;
    double scale = 1.0; // of the resolution, as a screen percentage over 100
    int samples = 64;   // jittered frames averaged per picture: antialiasing, depth of field and motion blur converge with more
    bool motionBlur = false;
    int motionSamples = 8; // moments across the shutter, out of samples
    bool transparent = false;
    bool hdr = false; // keep the scene's linear light too, for EXR
    /** Instead of the camera: an orbit around the subject (a turntable), yaw and pitch in degrees, framed to fit. */
    bool orbit = false;
    double orbitYaw = 0.0, orbitPitch = -15.0;
    /** Bounds the orbit frames and the light spin turns round, instead of the selection's or everything shown: for a subject that changes while it renders. */
    bool fixedSubject = false;
    glm::dvec3 subjectMin{0.0}, subjectMax{0.0};
    /** Degrees added to the environment's rotation (a turntable's light spin). */
    double environmentSpin = 0.0;
    /** "beauty", "wireframe" (edges over the beauty), "wireOnly" (edges alone), or "id": each object a flat colour from its path, exact, for compositing mattes. */
    std::string pass = "beauty";
    glm::vec3 wireColor{0.02f}; // linear
    /** "wireframe" leaves the objects set to alwaysInTimelapse without edges: they are the set, not the work. */
    bool plainBackdrop = false;
    /** Compositing passes written beside the beauty in a multilayer EXR: depth, normal, motion, cryptoObject, cryptoMaterial. */
    std::vector<std::string> passes;
};

/** The colour an object gets in the id pass: a hash of its path, saturated and mid-bright so neighbours stay apart. */
LILA_UI_API glm::vec3 idColor(const std::string& path);

struct Frame
{
    int width = 0, height = 0;
    std::vector<uint8_t> bgra; // display-encoded, top row first
    std::vector<float> hdr;    // RGBA linear light, when asked for
    /** Compositing passes and their header attributes (Cryptomatte manifests), written beside the beauty in an EXR. */
    std::vector<image::ExrChannel> layers;
    std::vector<image::ExrAttribute> layerAttrs;
};

/** The scene at `seconds` through the camera, as Options says. Throws std::runtime_error. */
LILA_UI_API Frame render(const Options& o, double seconds);

/**
 * Writes a frame by the path's extension: png, jpg, tga, tif, exr (linear light) or psd. Transparent colour is straight
 * unless premultiplied. Throws std::runtime_error.
 */
LILA_UI_API void write(const Frame& f, const std::string& path, bool transparent, bool premultiplied = false);

/** The last frame write() wrote, display-encoded; null before any. */
LILA_UI_API QImage lastImage();

/** Where renders go when nothing says: renders/<scene>.####.png (or the Render panel's format) beside the scene, or a Lila Renders folder at home. */
LILA_UI_API std::string defaultPattern();
/** The video defaultPattern() goes with: renders/<scene>.mp4, or the Render panel's format. */
LILA_UI_API std::string defaultVideo();
/** The path's extension, lower case without its dot; empty when it has none. A frame number's # is not one. */
LILA_UI_API std::string extension(const std::string& path);
/** path with ext in place of its extension, or added. */
LILA_UI_API std::string withExtension(std::string path, const std::string& ext);
/** path with suffix before its frame number run, or before its extension: "a.####.png" + "_tt" is "a_tt.####.png". */
LILA_UI_API std::string withSuffix(std::string path, const std::string& suffix);
/**
 * The output setting a shot ("frame", "range", "turntable", "timelapse") keeps its "path" or "video" under: turntables and
 * timelapses have their own, so a name typed for one is used as typed and never overwrites another's file.
 */
LILA_UI_API std::string shotKey(const std::string& key, const std::string& shot);
/** Where a shot's "path" or "video" goes: what was typed for it, else the default name, with the shot's suffix. */
LILA_UI_API std::string shotPath(const std::string& key, const std::string& shot, bool defaultOnly = false);
/** pattern with its run of # replaced by the frame number, zero padded to the run's length; added before the extension if missing. */
LILA_UI_API std::string framePath(const std::string& pattern, int frame);

/** Commands: render, renderSequence, renderTurntable, renderTimelapse. */
LILA_UI_API void registerCommands();
} // namespace lila::ui::renderOutput
