#include "scene/ImagePlane.h"

#include "core/TextMatch.h"
#include "ops/Command.h"
#include "ops/CommandOptions.h"
#include "core/Profile.h"
#include "core/Paths.h"
#include "scene/AttrBuilders.h"
#include "scene/Graph.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>

namespace lila::scene
{
using namespace attrdefs;

namespace
{
namespace ip = imagePlane;

constexpr uint32_t kPlaneStored = AttrInput | AttrStorable;
const std::vector<std::string> kFitNames = {"fill", "best", "horizontal", "vertical", "toSize"};
const std::vector<std::string> kDisplayModeNames = {"lookingThrough", "allViews"};
const std::vector<std::string> kDisplayColorNames = {"color", "grayscale"};
const std::vector<std::string> kPlacementNames = {"behind", "inScene", "inFront"};
const char* const kViews[] = {"persp", "top", "bottom", "front", "back", "left", "right"};

std::vector<AttrDef> imagePlaneAttrs()
{
    std::vector<AttrDef> a(size_t(int(ImagePlane::kCount) - int(Transform::kCount)));
    auto at = [&](int attr) -> AttrDef& { return a[size_t(attr - Transform::kCount)]; };
    at(ImagePlane::kImageName) = {.name = "imageName", .type = PlugType::String, .defaultValue = std::string(), .flags = kPlaneStored | AttrFile | AttrImage,
                                  .doc = "Image file (PNG, JPG, TGA, HDR, BMP) or video (MP4, MOV, MKV, WEBM, AVI). Relative paths resolve from the "
                                         "workspace root, then the scene folder."};
    at(ImagePlane::kUseFrameExtension) =
        boolAttr("useFrameExtension", false, "Image sequence: the file name's frame number follows the time slider.");
    at(ImagePlane::kFrameOffset) = {.name = "frameOffset", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = kPlaneStored,
                                    .doc = "Added to the current frame to pick the sequence file."};
    at(ImagePlane::kCamera) = {.name = "camera", .type = PlugType::String, .defaultValue = std::string(), .flags = kPlaneStored,
                               .doc = "View the plane follows (persp, front, side, top, ...). When empty, it is free in the world and its transform places it."};
    at(ImagePlane::kDisplayMode) =
        enumAttr("displayMode", kDisplayModeNames, 0, "Attached planes: only when looking through the camera, or in every view.");
    at(ImagePlane::kFit) = enumAttr("fit", kFitNames, 1,
                                    "How the image fills its frame (the film gate on a perspective camera, else width x height): fill crops, "
                                    "best fits inside, horizontal and vertical match one side, toSize stretches.");
    at(ImagePlane::kWidth) = floatAttr("width", 100.0, "Frame width, cm.", 0.0);
    at(ImagePlane::kHeight) = floatAttr("height", 100.0, "Frame height, cm. Ignored while maintainRatio is on.", 0.0);
    at(ImagePlane::kMaintainRatio) = boolAttr("maintainRatio", true, "Height follows the width at the image's aspect.");
    at(ImagePlane::kOffsetX) = floatAttr("offsetX", 0.0, "Moves the image right within its plane, cm.");
    at(ImagePlane::kOffsetY) = floatAttr("offsetY", 0.0, "Moves the image up within its plane, cm.");
    at(ImagePlane::kDepth) = floatAttr("depth", 1000.0,
                                       "Attached planes: distance in front of a perspective eye, or behind the origin along an orthographic view, cm.", 0.0);
    at(ImagePlane::kRotation) = floatAttr("rotation", 0.0, "Turns the image around the plane's normal, degrees.");
    at(ImagePlane::kAlphaGain) = floatAttr("alphaGain", 1.0, "Opacity, 0 to 1, times the image's own alpha.", 0.0, 1.0);
    at(ImagePlane::kBrightness) = floatAttr("brightness", 0.0, "Added to the displayed color, -1 to 1.", -1.0, 1.0);
    at(ImagePlane::kContrast) = floatAttr("contrast", 1.0, "Scales the displayed color around mid gray. 1 leaves it alone.", 0.0);
    at(ImagePlane::kDisplayColor) = enumAttr("displayColor", kDisplayColorNames, 0, "Show the image in color or as grayscale.");
    at(ImagePlane::kPlacement) =
        enumAttr("placement", kPlacementNames, 0, "Draw behind all geometry, depth tested in the scene, or in front of everything.");
    at(ImagePlane::kLocked) = boolAttr("locked", false, "Reference mode: the plane can't be picked in the viewport, only from the outliner.");
    at(ImagePlane::kStartFrame) = {.name = "startFrame", .type = PlugType::Float, .defaultValue = 0.0, .flags = kPlaneStored,
                                   .doc = "Video: the frame its first picture shows on, counted from the take's start while it belongs to takes."};
    at(ImagePlane::kFps) = floatAttr("fps", 0.0, "Video: frames per second to play it at. 0 uses the file's own rate.", 0.0);
    at(ImagePlane::kFps).flags = kPlaneStored;
    at(ImagePlane::kMedia) = {.name = "media", .type = PlugType::Bool, .defaultValue = false, .flags = AttrOutput | AttrHidden,
                              .doc = "Connected to the media of the takes it belongs to."};
    at(ImagePlane::kRegion) = {.name = "region", .type = PlugType::String, .defaultValue = std::string(), .flags = kPlaneStored | AttrHidden,
                               .doc = "The part of the picture shown, set by imagePlaneCut: JSON loops of [x, y] in the plane's local cm. Empty shows it all."};
    at(ImagePlane::kGuides) = {.name = "guides", .type = PlugType::String, .defaultValue = std::string(), .flags = kPlaneStored | AttrHidden,
                               .doc = "Guide lines drawn over the picture, set by imagePlaneGuide: JSON [x0, y0, x1, y1] in the plane's local cm."};
    at(ImagePlane::kDrawOrder) = {.name = "drawOrder", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = kPlaneStored | AttrChannelBox,
                                  .doc = "Higher draws in front of lower among planes with the same placement. A cut piece's adds to the plane it was cut from, so "
                                         "moving that plane moves the whole figure."};
    at(ImagePlane::kKeyBackground) = boolAttr("keyBackground", false, "Clears the picture's background: the color of its top left corner.");
    at(ImagePlane::kViews) = {.name = "views", .type = PlugType::String, .defaultValue = std::string(), .flags = kPlaneStored,
                              .doc = "Views the plane shows in, space separated (persp front ...), or none. Empty: free planes show in every view, attached "
                                     "ones as displayMode says."};
    at(ImagePlane::kFaceCamera) = boolAttr("faceCamera", false, "Free planes: turn to face whichever view draws it, keeping position and scale.");
    at(ImagePlane::kRecolor) = boolAttr("recolor", false, "Draw every visible pixel in color, keeping the image's alpha. For one-color icons.");
    at(ImagePlane::kColor) = vec3Attr("color", glm::dvec3(1.0), kPlaneStored | AttrKeyable | AttrColor, "The color recolor draws in.");
    at(ImagePlane::kKeyTolerance) =
        floatAttr("keyTolerance", 0.15, "How far from the background color a pixel still clears, 0 to 1. The outer half fades.", 0.0, 1.0);
    return a;
}

/** Index of an enum flag given by name (case-insensitive) or number. */
int64_t enumValue(const std::vector<std::string>& names, const json& v, const std::string& flag)
{
    if (v.is_number_integer() && v.get<int64_t>() >= 0 && size_t(v.get<int64_t>()) < names.size())
        return v.get<int64_t>();
    if (v.is_string())
        for (size_t i = 0; i < names.size(); ++i)
            if (textMatch::lower(names[i]) == textMatch::lower(v.get<std::string>()))
                return int64_t(i);
    std::string all;
    for (const std::string& n : names)
        all += (all.empty() ? "" : ", ") + n;
    throw CommandError("imagePlane: " + flag + " is one of " + all);
}

glm::dvec3 rotateInPlane(const glm::dvec3& u, const glm::dvec3& v, double degrees, bool second)
{
    double r = glm::radians(degrees), c = std::cos(r), s = std::sin(r);
    return second ? -s * u + c * v : c * u + s * v;
}

/** Frame box from width and height, the height following the image when maintainRatio is on. */
glm::dvec2 sizeBox(const ip::Settings& s, double aspect)
{
    double w = std::max(s.width, 0.0);
    return {w, s.maintainRatio ? w / aspect : std::max(s.height, 0.0)};
}

ip::Quad place(const ip::FitResult& f, const glm::dvec3& center, const glm::dvec3& right, const glm::dvec3& up, double rotation)
{
    ip::Quad q;
    q.center = center;
    q.halfU = rotateInPlane(right, up, rotation, false) * (f.size.x * 0.5);
    q.halfV = rotateInPlane(right, up, rotation, true) * (f.size.y * 0.5);
    q.uv = f.uv;
    return q;
}

/** The words of a views string (space or comma separated) as view names, without repeats. */
std::vector<std::string> splitViews(std::string text)
{
    std::ranges::replace(text, ',', ' ');
    std::istringstream in(text);
    std::vector<std::string> out;
    for (std::string w; in >> w;)
        if (std::string name = ip::cameraName(w); std::ranges::find(out, name) == out.end())
            out.push_back(name);
    return out;
}

/** View names from a views string or a list, checked. */
std::vector<std::string> parseViews(const json& v)
{
    std::string text;
    if (v.is_array())
    {
        for (const json& e : v)
            if (e.is_string())
                text += e.get<std::string>() + " ";
    }
    else if (v.is_string())
        text = v.get<std::string>();
    else
        throw CommandError("imagePlane: views is a list of view names");
    std::vector<std::string> out = splitViews(text);
    for (const std::string& name : out)
        if (name != "none" && !std::ranges::any_of(kViews, [&](const char* view) { return name == view; }))
            throw CommandError("imagePlane: views are persp, top, bottom, front, back, left, right, side or none, not '" + name + "'");
    return out;
}

std::string joinViews(const std::vector<std::string>& views)
{
    std::string out;
    for (const std::string& v : views)
        out += (out.empty() ? "" : " ") + v;
    return out;
}

std::string viewsString(const json& v)
{
    return joinViews(parseViews(v));
}

/** An SVG left for the page to color, as icon sets are: it has no color of its own. */
bool usesCurrentColor(const std::filesystem::path& file)
{
    if (textMatch::lower(paths::toUtf8(file.extension())) != ".svg")
        return false;
    std::ifstream in(file, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return text.find("currentColor") != std::string::npos;
}

void apply(Graph& g, Node& n, const Args& a)
{
    NodeId id = n.id();
    const auto& defs = n.type().attrs;
    auto setAttr = [&](int attr, PlugValue v) { g.setValue({id, attr, -1}, std::move(v)); };
    if (a.has("fileName"))
        setAttr(ImagePlane::kImageName, paths::storedPath(paths::fromUtf8(a.get<std::string>("fileName"))));
    if (a.has("camera"))
    {
        std::string cam = a.get<std::string>("camera");
        if (!ip::validCamera(cam))
            throw CommandError("imagePlane: camera is a view name (persp, top, bottom, front, back, left, right, side), a camera node or empty, not '" + cam + "'");
        setAttr(ImagePlane::kCamera, ip::cameraName(cam));
    }
    if (a.has("views"))
        setAttr(ImagePlane::kViews, viewsString(a.flags["views"]));
    if (a.has("showInAllViews"))
        setAttr(ImagePlane::kDisplayMode, int64_t(a.get<bool>("showInAllViews") ? ip::DisplayMode::AllViews : ip::DisplayMode::LookingThrough));
    for (int attr = ImagePlane::kUseFrameExtension; attr < ImagePlane::kCount; ++attr)
    {
        const AttrDef& d = defs[size_t(attr)];
        if (attr == ImagePlane::kCamera || attr == ImagePlane::kViews || !a.has(d.name))
            continue;
        const json& v = a.flags[d.name];
        if (d.type == PlugType::Enum)
            setAttr(attr, enumValue(d.enumNames, v, d.name));
        else
            try
            {
                setAttr(attr, fromJson(d, v));
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError("imagePlane: " + d.name + ": " + e.what());
            }
    }
}
} // namespace

namespace imagePlane
{
FitResult fit(Fit mode, glm::dvec2 box, double imageAspect)
{
    double a = imageAspect > 0.0 && std::isfinite(imageAspect) ? imageAspect : 1.0;
    box = glm::max(box, glm::dvec2(0.0));
    double boxAspect = box.y > 0.0 ? box.x / box.y : a;
    FitResult r;
    r.size = box;
    switch (mode)
    {
    case Fit::Fill:
        if (a > boxAspect)
        {
            double w = boxAspect / a;
            r.uv = {0.5 - w * 0.5, 0.0, 0.5 + w * 0.5, 1.0};
        }
        else
        {
            double h = a / boxAspect;
            r.uv = {0.0, 0.5 - h * 0.5, 1.0, 0.5 + h * 0.5};
        }
        break;
    case Fit::Best: r.size = a > boxAspect ? glm::dvec2(box.x, box.x / a) : glm::dvec2(box.y * a, box.y); break;
    case Fit::Horizontal: r.size = {box.x, box.x / a}; break;
    case Fit::Vertical: r.size = {box.y * a, box.y}; break;
    case Fit::ToSize: break;
    }
    return r;
}

std::array<glm::dvec3, 4> Quad::corners() const
{
    return {center - halfU + halfV, center + halfU + halfV, center + halfU - halfV, center - halfU - halfV};
}

glm::dvec3 Quad::normal() const
{
    glm::dvec3 n = glm::cross(halfU, halfV);
    double len = glm::length(n);
    return len > 0.0 ? n / len : glm::dvec3(0, 0, 1);
}

Settings settings(const Node& n)
{
    Settings s;
    s.fit = Fit(std::clamp<int64_t>(n.as<int64_t>(ImagePlane::kFit), 0, int64_t(Fit::ToSize)));
    s.width = n.as<double>(ImagePlane::kWidth);
    s.height = n.as<double>(ImagePlane::kHeight);
    s.maintainRatio = n.as<bool>(ImagePlane::kMaintainRatio);
    s.offset = {n.as<double>(ImagePlane::kOffsetX), n.as<double>(ImagePlane::kOffsetY)};
    s.depth = n.as<double>(ImagePlane::kDepth);
    s.rotation = n.as<double>(ImagePlane::kRotation);
    return s;
}

Region region(const Node& n)
{
    Region r;
    const std::string& text = n.as<std::string>(ImagePlane::kRegion);
    if (text.empty())
        return r;
    json j = json::parse(text, nullptr, false);
    if (!j.is_array())
        return r;
    for (const json& loop : j)
    {
        if (!loop.is_array())
            continue;
        std::vector<glm::dvec2>& out = r.emplace_back();
        for (const json& p : loop)
            if (p.is_array() && p.size() >= 2 && p[0].is_number() && p[1].is_number())
                out.emplace_back(p[0].get<double>(), p[1].get<double>());
        if (out.size() < 3)
            r.pop_back();
    }
    return r;
}

std::string regionString(const Region& r)
{
    json j = json::array();
    for (const auto& loop : r)
    {
        json l = json::array();
        for (const glm::dvec2& p : loop)
            l.push_back({p.x, p.y});
        j.push_back(std::move(l));
    }
    return j.dump();
}

std::vector<glm::dvec4> guides(const Node& n)
{
    std::vector<glm::dvec4> out;
    json j = json::parse(n.as<std::string>(ImagePlane::kGuides), nullptr, false);
    if (j.is_array())
        for (const json& l : j)
            if (l.is_array() && l.size() == 4 && std::ranges::all_of(l, [](const json& v) { return v.is_number(); }))
                out.emplace_back(l[0].get<double>(), l[1].get<double>(), l[2].get<double>(), l[3].get<double>());
    return out;
}

int64_t drawOrder(const Graph& g, const Node& n)
{
    int64_t order = 0;
    for (const Node* p = &n; p && p->type().isA("imagePlane"); p = g.node(g.parent(p->id())))
        order += p->as<int64_t>(ImagePlane::kDrawOrder);
    return order;
}

Region shownRegion(const Node& n, double aspect)
{
    Region r = region(n);
    if (!r.empty())
        return r;
    if (aspect > 0.0 && std::isfinite(aspect))
    {
        std::vector<glm::dvec2>& loop = r.emplace_back();
        for (const glm::dvec3& c : layoutFree(settings(n), glm::dmat4(1.0), aspect).corners())
            loop.emplace_back(c.x, c.y);
        return r;
    }
    double h = 100.0 * (std::max({n.as<double>(ImagePlane::kWidth), n.as<double>(ImagePlane::kHeight), 1.0}) +
                        std::abs(n.as<double>(ImagePlane::kOffsetX)) + std::abs(n.as<double>(ImagePlane::kOffsetY)));
    return {{{-h, -h}, {h, -h}, {h, h}, {-h, h}}};
}

Quad layoutFree(const Settings& s, const glm::dmat4& world, double imageAspect)
{
    FitResult f = fit(s.fit, sizeBox(s, imageAspect > 0.0 ? imageAspect : 1.0), imageAspect);
    glm::dvec3 center(world * glm::dvec4(s.offset, 0.0, 1.0));
    return place(f, center, glm::dvec3(world[0]), glm::dvec3(world[1]), s.rotation);
}

glm::dmat4 facing(const glm::dmat4& world, const CameraFrame& cam)
{
    const glm::dvec3 right = glm::normalize(cam.right), up = glm::normalize(cam.up);
    glm::dmat4 m = world;
    m[0] = glm::dvec4(right * glm::length(glm::dvec3(world[0])), 0.0);
    m[1] = glm::dvec4(up * glm::length(glm::dvec3(world[1])), 0.0);
    m[2] = glm::dvec4(glm::cross(right, up) * glm::length(glm::dvec3(world[2])), 0.0);
    return m;
}

Quad layoutAttached(const Settings& s, const CameraFrame& cam, double imageAspect)
{
    double aspect = imageAspect > 0.0 ? imageAspect : 1.0;
    glm::dvec3 right = glm::normalize(cam.right), up = glm::normalize(cam.up), forward = glm::normalize(cam.forward);
    glm::dvec3 shift = right * s.offset.x + up * s.offset.y;
    if (cam.ortho)
        return place(fit(s.fit, sizeBox(s, aspect), aspect), forward * s.depth + shift, right, up, s.rotation);
    double depth = std::max(s.depth, 1e-3);
    glm::dvec2 box = s.fit == Fit::ToSize ? sizeBox(s, aspect) : cam.film * (2.0 * depth);
    return place(fit(s.fit, box, aspect), cam.eye + forward * depth + shift, right, up, s.rotation);
}

std::string frameFile(const std::string& path, int64_t frame)
{
    size_t nameStart = path.find_last_of("/\\");
    nameStart = nameStart == std::string::npos ? 0 : nameStart + 1;
    auto padded = [frame](size_t width) {
        std::string digits = std::to_string(frame < 0 ? -frame : frame);
        if (digits.size() < width)
            digits.insert(0, width - digits.size(), '0');
        return (frame < 0 ? "-" : "") + digits;
    };

    size_t hashEnd = path.find_last_of('#');
    if (hashEnd != std::string::npos && hashEnd >= nameStart)
    {
        size_t hashStart = hashEnd;
        while (hashStart > nameStart && path[hashStart - 1] == '#')
            --hashStart;
        return path.substr(0, hashStart) + padded(hashEnd - hashStart + 1) + path.substr(hashEnd + 1);
    }

    size_t dot = path.find_last_of('.');
    size_t stemEnd = dot == std::string::npos || dot < nameStart ? path.size() : dot;
    size_t end = stemEnd;
    while (end > nameStart && !std::isdigit(static_cast<unsigned char>(path[end - 1])))
        --end;
    if (end == nameStart)
        return path;
    size_t start = end;
    while (start > nameStart && std::isdigit(static_cast<unsigned char>(path[start - 1])))
        --start;
    return path.substr(0, start) + padded(end - start) + path.substr(end);
}

std::string cameraName(const std::string& value)
{
    std::string v = textMatch::lower(value);
    if (v == "side")
        return "right";
    // Camera node names keep their case; only the views' names are case blind.
    return std::ranges::any_of(kViews, [&](const char* view) { return v == view; }) ? v : value;
}

std::vector<std::string> views(const Node& n)
{
    return splitViews(n.as<std::string>(ImagePlane::kViews));
}

bool showsIn(const Node& n, const std::string& view)
{
    if (std::vector<std::string> list = views(n); !list.empty())
        return std::ranges::find(list, view) != list.end();
    const std::string camera = cameraName(n.as<std::string>(ImagePlane::kCamera));
    return camera.empty() || camera == view || DisplayMode(n.as<int64_t>(ImagePlane::kDisplayMode)) == DisplayMode::AllViews;
}

std::vector<std::string> allViews()
{
    return {std::begin(kViews), std::end(kViews)};
}

bool validCamera(const std::string& value)
{
    std::string v = cameraName(value);
    if (v.empty() || std::ranges::any_of(kViews, [&](const char* view) { return v == view; }))
        return true;
    const std::vector<NodeId> found = Graph::current().findAll(v);
    return found.size() == 1 && Graph::current().node(found[0])->type().isA("camera");
}
} // namespace imagePlane

void registerImagePlaneTypes()
{
    if (types::find("imagePlane"))
        return;
    NodeType t;
    t.name = "imagePlane";
    t.icon = "photo";
    t.base = types::find("transform");
    t.dag = true;
    t.ownAttrs = imagePlaneAttrs();
    t.create = [] { return std::make_unique<ImagePlane>(); };
    types::registerType(std::move(t));
}

void registerImagePlaneCommands()
{
    using T = ArgType;
    if (ops::find("imagePlane"))
        return;
    registerImagePlaneCutCommand();
    std::vector<FlagDef> flags = {
        {"fileName", "f", T::String, nullptr, "Image file, stored relative to the workspace root (or the scene folder without one)."},
        nodeFlag({"camera", "c", T::String, nullptr, "View to follow: persp, front, side (right), top, ..., or a camera node. Empty for a free plane."}, "camera"),
        {"name", "n", T::String, nullptr, "Name; made unique."},
        {"showInAllViews", "sia", T::Bool, nullptr, "Show an attached plane in every view, not only through its camera."},
        {"skipSelect", "ss", T::Bool, false, "Don't select the new plane."},
        {"useFrameExtension", "ufe", T::Bool, nullptr, "Image sequence following the time slider."},
        {"frameOffset", "fo", T::Int, nullptr, "Added to the current frame for the sequence file or video frame."},
        {"startFrame", "sf", T::Float, nullptr, "Video: the frame its first picture shows on."},
        {"fps", "fps", T::Float, nullptr, "Video: playback rate; 0 for the file's own.", {}, {}, 0.0},
        {"fit", "fi", T::String, nullptr, "How the image fills its frame.", kFitNames},
        {"width", "w", T::Float, nullptr, "Frame width, cm.", {}, {}, 0.0},
        {"height", "h", T::Float, nullptr, "Frame height, cm (with maintainRatio off).", {}, {}, 0.0},
        {"maintainRatio", "mr", T::Bool, nullptr, "Height follows the image's aspect."},
        {"offsetX", "ox", T::Float, nullptr, "Shift right within the plane, cm."},
        {"offsetY", "oy", T::Float, nullptr, "Shift up within the plane, cm."},
        {"depth", "d", T::Float, nullptr, "Distance from a perspective eye, or behind the origin along an orthographic view, cm.", {}, {}, 0.0},
        {"rotation", "ro", T::Float, nullptr, "Degrees around the plane's normal."},
        {"alphaGain", "ag", T::Float, nullptr, "Opacity, 0 to 1.", {}, {}, 0.0, 1.0},
        {"brightness", "br", T::Float, nullptr, "Added to the displayed color.", {}, {}, -1.0, 1.0},
        {"contrast", "ct", T::Float, nullptr, "Scales the displayed color around mid gray.", {}, {}, 0.0},
        {"displayColor", "dc", T::String, nullptr, "color or grayscale.", kDisplayColorNames},
        {"displayMode", "dm", T::String, nullptr, "lookingThrough or allViews.", kDisplayModeNames},
        {"placement", "pl", T::String, nullptr, "behind, inScene or inFront of the geometry.", kPlacementNames},
        {"views", "vw", T::String, nullptr, "Views it shows in, space separated (persp front ...). Empty for the default."},
        {"locked", "lk", T::Bool, nullptr, "Not pickable in the viewport (reference mode)."},
        {"drawOrder", "do", T::Int, nullptr, "Higher draws in front of lower among planes with the same placement."},
        {"faceCamera", "fc", T::Bool, nullptr, "Turn a free plane to face whichever view draws it."},
        {"recolor", "rc", T::Bool, nullptr, "Draw every visible pixel in color, keeping the image's alpha."},
        {"color", "col", T::List, nullptr, "The color recolor draws in, linear [r, g, b]."},
        {"keyBackground", "kb", T::Bool, nullptr, "Clear the picture's background (its top left corner's color)."},
        {"keyTolerance", "kt", T::Float, nullptr, "How far from the background color still clears, 0 to 1.", {}, {}, 0.0, 1.0},
    };
    ops::registerCommand({
        .name = "imagePlane",
        .doc = "Create an image plane for modelling from reference images, or edit the image plane named. Returns its name.",
        .positionalDoc = "imagePlane to edit (omit to create one)",
        .flags = std::move(flags),
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = Graph::current();
            Node* n = nullptr;
            if (!a.positional.empty())
            {
                std::string target = a.positional[0].get<std::string>();
                n = g.find(target);
                if (!n || !n->type().isA("imagePlane"))
                    throw CommandError("imagePlane: " + target + " is not an image plane");
            }
            else
            {
                try
                {
                    n = g.createNode(*types::find("imagePlane"), a.get<std::string>("name", "imagePlane"));
                }
                catch (const std::invalid_argument& e)
                {
                    throw CommandError(std::string("imagePlane: ") + e.what());
                }
            }
            try
            {
                apply(g, *n, a);
            }
            catch (const CommandError&)
            {
                // A bad flag leaves no half-made plane behind.
                if (a.positional.empty())
                    g.deleteNode(n->id());
                throw;
            }
            if (a.positional.empty() && !a.get<bool>("skipSelect", false))
                g.select({n->id()});
            return n->path();
        },
    });

    ops::registerCommand({
        .name = "sceneIcon",
        .doc = "Place a flat icon in the scene: an SVG or image file, or one of Lila's own icons by name (\"map-pin\", \"alert-triangle\"). It is "
               "an image plane that faces the camera and is hidden by geometry in front of it. It moves, parents, hides and saves like "
               "any object, and makes no mesh. Returns its name.",
        .positionalDoc = "file or icon name",
        .flags = {{"position", "p", T::List, nullptr, "World position, [x, y, z]. Default: the origin."},
                  {"size", "s", T::Float, 20.0, "Width, cm.", {}, {}, 1e-3},
                  {"color", "col", T::List, nullptr,
                   "Linear [r, g, b] to draw it in. By default a file keeps its own colors, and a one-color icon (Lila's, or an SVG using currentColor) is white."},
                  {"faceCamera", "fc", T::Bool, true, "Turn to face whichever view draws it."},
                  {"onTop", "ot", T::Bool, false, "Draw over all geometry."},
                  {"parent", "", T::String, nullptr, "Object to parent it under."},
                  {"name", "n", T::String, nullptr, "Name; made unique. Default: the icon's."},
                  {"skipSelect", "ss", T::Bool, false, "Don't select the new icon."}},
        .run = [](const Args& a) -> json {
            if (a.positional.empty() || !a.positional[0].is_string())
                throw CommandError("sceneIcon: give an image file or an icon name");
            const std::string icon = a.positional[0].get<std::string>();
            const std::string ref = paths::iconPath(icon);
            const std::string stored = paths::isBuiltinIcon(ref) ? ref : paths::storedPath(paths::fromUtf8(ref));
            const std::filesystem::path file = paths::resolvePath(stored);
            std::error_code ec;
            if (!std::filesystem::is_regular_file(file, ec))
                throw CommandError("sceneIcon: " + icon + (paths::isBuiltinIcon(ref) ? " is not one of Lila's icons" : " was not found"));
            auto vec = [&](const char* flag) {
                const json& v = a.flags[flag];
                if (!v.is_array() || v.size() != 3 || !std::ranges::all_of(v, [](const json& e) { return e.is_number(); }))
                    throw CommandError(std::string("sceneIcon: ") + flag + " is three numbers");
                return glm::dvec3(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
            };
            const std::optional<glm::dvec3> color = a.has("color") ? std::optional(vec("color")) : std::nullopt;
            const glm::dvec3 at = a.has("position") ? vec("position") : glm::dvec3(0.0);
            Graph& g = Graph::current();
            NodeId parent = kNoNode;
            if (a.has("parent"))
            {
                Node* p = g.find(a.get<std::string>("parent"));
                if (!p || !p->type().isA("transform"))
                    throw CommandError("sceneIcon: no object named " + a.get<std::string>("parent"));
                parent = p->id();
            }
            std::string stem = paths::toUtf8(file.stem());
            std::ranges::replace_if(stem, [](char c) { return c == '-' || c == ' ' || c == '.'; }, '_');
            Node* n = nullptr;
            try
            {
                n = g.createNode(*types::find("imagePlane"), a.get<std::string>("name", Graph::validName(stem) ? stem : std::string("Icon")), parent);
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError(std::string("sceneIcon: ") + e.what());
            }
            const NodeId id = n->id();
            g.setValue({id, ImagePlane::kImageName, -1}, stored);
            g.setValue({id, ImagePlane::kWidth, -1}, a.get<double>("size", 20.0));
            g.setValue({id, ImagePlane::kFaceCamera, -1}, a.get<bool>("faceCamera", true));
            g.setValue({id, ImagePlane::kPlacement, -1}, int64_t(a.get<bool>("onTop", false) ? ip::Placement::InFront : ip::Placement::InScene));
            if (color || paths::isBuiltinIcon(ref) || usesCurrentColor(file))
            {
                g.setValue({id, ImagePlane::kRecolor, -1}, true);
                g.setValue({id, ImagePlane::kColor, -1}, color.value_or(glm::dvec3(1.0)));
            }
            g.evaluate();
            const glm::dmat4 toParent = glm::inverse(n->as<glm::dmat4>(Transform::kParentMatrix));
            g.setValue({id, Transform::kTranslate, -1}, glm::dvec3(toParent * glm::dvec4(at, 1.0)));
            if (!a.get<bool>("skipSelect", false))
                g.select({id});
            return n->path();
        },
    });

    {
        ops::options::Override icon;
        icon.order = {"size", "color", "faceCamera", "onTop"};
        icon.hidden = {"position", "parent", "name", "skipSelect"};
        icon.ranges["size"] = {1e-3, 1e5, 1.0, " cm"};
        icon.docs = "reference-images?id=scene-icons";
        ops::options::setOverride("sceneIcon", std::move(icon));
    }

    ops::registerCommand({
        .name = "imagePlaneView",
        .doc = "Sets which views image planes show in: only the view, also the view, not the view, or back to the default. Returns the planes.",
        .positionalDoc = "image planes (omit for the selected ones)",
        .flags = {{"view", "v", T::String, nullptr, "View: persp, top, bottom, front, back, left, right or side.",
                   {"persp", "top", "bottom", "front", "back", "left", "right", "side"}},
                  {"mode", "m", T::String, std::string("only"), "only, add, remove, or all (the default views again).", {"only", "add", "remove", "all"}}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            std::vector<Node*> planes;
            if (a.positional.empty())
            {
                for (NodeId id : g.selection())
                    if (Node* n = g.node(id); n && n->type().isA("imagePlane"))
                        planes.push_back(n);
            }
            else
                for (const json& p : a.positional)
                {
                    Node* n = g.find(p.get<std::string>());
                    if (!n || !n->type().isA("imagePlane"))
                        throw CommandError("imagePlaneView: " + p.get<std::string>() + " is not an image plane");
                    planes.push_back(n);
                }
            if (planes.empty())
                throw CommandError("imagePlaneView: select an image plane or name one");
            const std::string mode = textMatch::lower(a.get<std::string>("mode", "only"));
            std::string view;
            if (mode != "all")
            {
                std::vector<std::string> v = parseViews(a.get<std::string>("view", ""));
                if (v.size() != 1)
                    throw CommandError("imagePlaneView: give one view");
                view = v[0];
            }
            json out = json::array();
            for (Node* n : planes)
            {
                // The views it shows in now, so adding to or removing from the default starts from what is on screen.
                std::vector<std::string> shown;
                for (const std::string& v : ip::allViews())
                    if (ip::showsIn(*n, v))
                        shown.push_back(v);
                std::vector<std::string> next;
                if (mode == "only")
                    next = {view};
                else if (mode == "add")
                {
                    next = shown;
                    if (std::ranges::find(next, view) == next.end())
                        next.push_back(view);
                }
                else if (mode == "remove")
                    std::ranges::copy_if(shown, std::back_inserter(next), [&](const std::string& v) { return v != view; });
                else if (mode != "all")
                    throw CommandError("imagePlaneView: mode is only, add, remove or all");
                // An empty list is the default, so hiding a plane from its last view stores none.
                std::string value = next.empty() ? std::string("none") : joinViews(next);
                // A list naming every view says nothing a free plane's default does not.
                if (mode == "all" || (next.size() == ip::allViews().size() && ip::cameraName(n->as<std::string>(ImagePlane::kCamera)).empty()))
                    value.clear();
                g.setValue({n->id(), ImagePlane::kViews, -1}, value);
                out.push_back(n->path());
            }
            return out;
        },
    });
}
} // namespace lila::scene

