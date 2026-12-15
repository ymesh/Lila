#include "mcp/ReferenceImage.h"

#include "core/Paths.h"
#include "core/Workspace.h"
#include "mcp/McpServer.h"
#include "ops/Command.h"
#include "python/Python.h"

#include <format>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <netlistmgr.h>
#endif
#include <fstream>

namespace lila::mcp
{
namespace
{
namespace fs = std::filesystem;

/** Images up to this size download without asking; bigger ones need confirm=true. */
constexpr double kAskAboveMb = 5.0;

fs::path referenceDir()
{
    const Workspace& ws = Workspace::get();
    return (ws.isOpen() ? ws.root() / ".lila" : paths::userConfigDir()) / "reference";
}

/**
 * Asks for the image's size and type, downloads it unless it is too big to take without asking, retrying a dropped
 * link with backoff. Runs in Lila's Python, whose urllib has SSL in every build. Evaluates to a JSON string.
 */
constexpr const char* kFetch = R"PY(
def _lila_fetch_reference(url, folder, ask_above, confirm, out):
    with open(out, "w", encoding="utf-8") as f:
        f.write(_lila_fetch_reference_json(url, folder, ask_above, confirm))


def _lila_fetch_reference_json(url, folder, ask_above, confirm):
    import json, os, time, hashlib, urllib.request, urllib.parse
    headers = {"User-Agent": "Lila reference image"}
    def open_(method):
        return urllib.request.urlopen(urllib.request.Request(url, method=method, headers=headers), timeout=20)
    size, kind = None, ""
    try:
        with open_("HEAD") as r:
            size = r.headers.get("Content-Length")
            kind = r.headers.get("Content-Type", "")
    except Exception:
        pass
    mb = int(size) / 1e6 if size and size.isdigit() else None
    if kind and not kind.startswith("image/"):
        return json.dumps({"error": f"that address serves {kind}, not an image. Open the image itself (its direct link)."})
    if not confirm and (mb is None or mb > ask_above):
        what = f"{mb:.1f} MB" if mb is not None else "of unknown size"
        return json.dumps({"ask": f"The image is {what} ({kind or 'type unknown'}) from {urllib.parse.urlparse(url).netloc}. Call again with confirm=true to download it."})
    ext = {"image/png": ".png", "image/jpeg": ".jpg", "image/webp": ".webp", "image/gif": ".gif", "image/bmp": ".bmp"}.get(kind.split(";")[0].strip())
    if not ext:
        ext = os.path.splitext(urllib.parse.urlparse(url).path)[1].lower() or ".png"
    os.makedirs(folder, exist_ok=True)
    path = os.path.join(folder, hashlib.sha1(url.encode()).hexdigest()[:12] + ext)
    last = None
    for attempt in range(3):
        try:
            with open_("GET") as r, open(path + ".part", "wb") as f:
                if not (r.headers.get("Content-Type", "image/").startswith("image/")):
                    return json.dumps({"error": "that address does not serve an image"})
                while True:
                    block = r.read(1 << 16)
                    if not block:
                        break
                    f.write(block)
            os.replace(path + ".part", path)
            return json.dumps({"path": path.replace("\\", "/"), "bytes": os.path.getsize(path)})
        except Exception as e:
            last = e
            time.sleep(1.5 * (attempt + 1))
    return json.dumps({"error": f"download failed: {last}"})
)PY";

std::string pyString(const std::string& s) { return json(s).dump(); }

/** Whether Windows says the connection costs by the byte (metered, over its data limit or roaming). False elsewhere. */
bool meteredConnection()
{
#ifdef _WIN32
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool metered = false;
    INetworkCostManager* costs = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL, __uuidof(INetworkCostManager),
                                   reinterpret_cast<void**>(&costs))))
    {
        DWORD cost = 0;
        if (SUCCEEDED(costs->GetCost(&cost, nullptr)))
            metered = (cost & (NLM_CONNECTION_COST_VARIABLE | NLM_CONNECTION_COST_OVERDATALIMIT | NLM_CONNECTION_COST_ROAMING)) != 0;
        costs->Release();
    }
    // Only undo what this call did: Qt's thread may already have COM set up another way.
    if (init == S_OK || init == S_FALSE)
        CoUninitialize();
    return metered;
#else
    return false;
#endif
}
} // namespace

void registerReferenceImage()
{
    Server::get().addTool({
        .name = "reference_image",
        .description = "Download a reference image into the project and show it on an image plane at real scale, to model against. "
                       "url= is a direct link to the image, or path= a file on this computer. camera='side' (or front, top) puts it "
                       "behind that view, and width= is the real width the picture covers in cm. An image over 5 MB, or of unknown "
                       "size, downloads only with confirm=true, and so does any image on a metered connection.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"url", {{"type", "string"}, {"description", "Direct link to a PNG, JPEG or WebP image."}}},
                          {"path", {{"type", "string"}, {"description", "An image file already on this computer, instead of url."}}},
                          {"camera", {{"type", "string"}, {"description", "View it sits behind: side, front, top, ... (default side)."}}},
                          {"width", {{"type", "number"}, {"description", "Real width the picture covers, cm."}}},
                          {"name", {{"type", "string"}}},
                          {"confirm", {{"type", "boolean"}, {"description", "Download even when it is big or its size is unknown."}}}}}},
        .run = [](const json& args) -> std::string {
            std::string file = args.value("path", "");
            std::string note;
            if (file.empty())
            {
                const std::string url = args.value("url", "");
                if (!url.starts_with("http://") && !url.starts_with("https://"))
                    throw std::runtime_error("give url= (http or https) or path=");
                const fs::path result = fs::temp_directory_path() / "lila-reference-image.json";
                std::error_code ec;
                fs::remove(result, ec);
                python::run(kFetch, "<reference_image>");
                // On a metered connection every download asks first.
                const bool metered = meteredConnection();
                python::run(std::format("_lila_fetch_reference({}, {}, {}, {}, {})", pyString(url), pyString(paths::toUtf8(referenceDir())),
                                        metered ? 0.0 : kAskAboveMb, args.value("confirm", false) ? "True" : "False", pyString(paths::toUtf8(result))),
                            "<reference_image>");
                std::ifstream in(result, std::ios::binary);
                json out = in ? json::parse(in, nullptr, false) : json();
                if (!out.is_object())
                    throw std::runtime_error("The download step failed. get_log has the error.");
                if (out.contains("ask"))
                    return (metered ? std::string("This connection is metered. ") : std::string()) + out["ask"].get<std::string>();
                if (out.contains("error"))
                    throw std::runtime_error(out["error"].get<std::string>());
                file = out["path"].get<std::string>();
                note = std::format("Downloaded {:.0f} KB to {}. ", out.value("bytes", 0) / 1024.0, file);
            }
            else if (!fs::exists(paths::fromUtf8(file)))
                throw std::runtime_error("no file at " + file);
            json call = {{"fileName", file}, {"camera", args.value("camera", std::string("side"))}, {"locked", true}, {"maintainRatio", true}};
            if (args.contains("width"))
                call["width"] = args["width"];
            if (args.contains("name"))
                call["name"] = args["name"];
            const std::string plane = ops::execute("imagePlane", call).get<std::string>();
            return note + std::format("Image plane {} behind the {} view{}. Capture that view to compare your model with it.", plane,
                                      call["camera"].get<std::string>(),
                                      args.contains("width") ? std::format(", {} cm wide", args["width"].dump()) : std::string());
        },
    });
}
} // namespace lila::mcp
