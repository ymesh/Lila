#include "core/CrashUpload.h"

#include "core/CrashCapture.h"
#include "core/CrashReport.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <regex>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#endif

namespace lila::crash::upload
{
namespace
{
using json = nlohmann::json;

constexpr const wchar_t* kSentryHost = L"o4511855798714368.ingest.us.sentry.io";
constexpr const wchar_t* kSentryPath = L"/api/4512340915781632/minidump/?sentry_key=01d4a8eeb6bfec53a77022aff79d50ff";

json readJsonFile(const fs::path& file)
{
    std::ifstream in(file);
    if (!in)
        return nullptr;
    return json::parse(in, nullptr, false);
}

void writeJsonFile(const fs::path& file, const json& j)
{
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    fs::path tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out)
            return;
        out << j.dump(2);
    }
    fs::rename(tmp, file, ec);
}

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

/** A code file keeps its name; anything else could name the user's work. */
std::string redactPath(const std::string& path)
{
    size_t slash = path.find_last_of("\\/");
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    std::string ext = lower(fs::path(name).extension().string());
    static const char* code[] = {".cpp", ".h", ".hpp", ".inl", ".c", ".dll", ".exe", ".pyd", ".pdb"};
    if (std::find(std::begin(code), std::end(code), ext) != std::end(code))
        return name;
    std::string l = lower(path);
    if (ext == ".py" && (l.find("/lila/") != std::string::npos || l.find("\\lila\\") != std::string::npos))
        return name;
    return "<path>";
}

std::string redactPaths(const std::string& text)
{
    static const std::regex path(R"((?:[A-Za-z]:|\\\\[^\\/\s]+)[\\/][^\s"'<>|*?:()\[\]]*|/(?:home|Users)/[^\s"'<>|*?:()\[\]]*)");
    std::string out;
    auto last = text.cbegin();
    for (std::sregex_iterator it(text.begin(), text.end(), path), end; it != end; ++it)
    {
        out.append(last, text.cbegin() + it->position());
        out += redactPath(it->str());
        last = text.cbegin() + it->position() + it->length();
    }
    out.append(last, text.cend());
    return out;
}

std::string replaceSecrets(std::string text, const std::vector<std::string>& secrets)
{
    for (const std::string& s : secrets)
    {
        if (s.size() < 3)
            continue;
        std::string escaped = std::regex_replace(s, std::regex(R"([.^$|()\[\]{}*+?\\])"), R"(\$&)");
        text = std::regex_replace(text, std::regex(escaped, std::regex::icase), "<redacted>");
    }
    return text;
}
} // namespace

Consent readConsent(const fs::path& file)
{
    Consent c;
    json j = readJsonFile(file);
    if (!j.is_object())
        return c;
    c.offer = j.value("offer", false);
    c.send = c.offer && j.value("send", false);
    c.userOff = !c.offer && j.value("userOff", false);
    c.prefsFile = fs::path(std::u8string(reinterpret_cast<const char8_t*>(j.value("prefsFile", std::string()).c_str())));
    return c;
}

void writeConsent(const fs::path& file, const Consent& c)
{
    std::u8string prefs = c.prefsFile.u8string();
    writeJsonFile(file, {{"offer", c.offer}, {"send", c.send}, {"userOff", c.userOff}, {"prefsFile", std::string(prefs.begin(), prefs.end())}});
}

void setSend(const fs::path& consentFile, bool on)
{
    Consent c = readConsent(consentFile);
    c.send = c.offer && on;
    writeConsent(consentFile, c);
    if (c.prefsFile.empty())
        return;
    json prefs = readJsonFile(c.prefsFile);
    if (!prefs.is_object())
        prefs = json::object();
    prefs["telemetry"]["crashSend"] = c.send ? "auto" : "ask";
    writeJsonFile(c.prefsFile, prefs);
}

/** "12:04:03.342 polyCube(name='x')" to "12:04:03.342 polyCube": the time and the command, never its arguments. */
static std::string commandNameOnly(std::string_view line)
{
    const size_t start = line.find_first_not_of(' ');
    if (start == std::string_view::npos)
        return std::string();
    size_t name = start;
    if (const size_t gap = line.find(' ', start); gap != std::string_view::npos &&
        line.substr(start, gap - start).find_first_not_of("0123456789:.") == std::string_view::npos)
        name = line.find_first_not_of(' ', gap);
    if (name == std::string_view::npos)
        return std::string(line);
    return std::string(line.substr(0, std::min(line.size(), line.find_first_of("( ", name))));
}

namespace
{
/** Text inside raw bytes, `Width` bytes to a character: 1 for UTF-8, 2 for UTF-16LE. */
template <size_t Width>
struct TextView
{
    std::string& bytes;
    size_t base; // UTF-16 text in a dump may start on an odd byte

    size_t size() const { return (bytes.size() - base) / Width; }
    /** The character at i, lower case; 0 past the end. Anything outside ASCII is 1, which matches no separator. */
    char at(size_t i) const
    {
        if (i >= size())
            return 0;
        const size_t p = base + i * Width;
        if constexpr (Width == 2)
            if (bytes[p + 1] != 0)
                return 1;
        const auto c = static_cast<unsigned char>(bytes[p]);
        return c < 0x80 ? char(std::tolower(c)) : char(1);
    }
    bool startsAt(size_t i, std::string_view lowerText) const
    {
        for (size_t k = 0; k < lowerText.size(); ++k)
            if (at(i + k) != lowerText[k])
                return false;
        return true;
    }
    void mask(size_t from, size_t to)
    {
        for (size_t i = from; i < to; ++i)
            for (size_t b = 0; b < Width; ++b)
                bytes[base + i * Width + b] = b == 0 ? 'x' : 0;
    }
};

bool separator(char c)
{
    return c == '\\' || c == '/';
}

bool endsSegment(char c)
{
    return separator(c) || (c >= 0 && c < 32 && c != 1) || std::string_view("\"'<>|*?:;,").find(c) != std::string_view::npos;
}

template <size_t Width>
void maskNames(TextView<Width> text, const std::vector<std::string>& names)
{
    constexpr size_t kLongestName = 256;
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char c = text.at(i);
        if (!separator(c) && c != '=')
            continue;
        size_t start = i + 1;
        if (separator(c))
        {
            for (std::string_view parent : {std::string_view("users"), std::string_view("home")})
                if (text.startsAt(start, parent) && separator(text.at(start + parent.size())))
                {
                    size_t from = start + parent.size();
                    // Escaped text has the separator twice.
                    while (separator(text.at(from)))
                        ++from;
                    size_t to = from;
                    while (to - from < kLongestName && !endsSegment(text.at(to)))
                        ++to;
                    if (to - from < kLongestName)
                        text.mask(from, to);
                }
        }
        for (const std::string& name : names)
            if (text.startsAt(start, name) && endsSegment(text.at(start + name.size())))
                text.mask(start, start + name.size());
    }
}
} // namespace

void maskUserNames(std::string& bytes, const std::vector<std::string>& names)
{
    std::vector<std::string> plain;
    for (const std::string& n : names)
        if (!n.empty() && std::all_of(n.begin(), n.end(), [](unsigned char c) { return c >= 32 && c < 0x80; }))
            plain.push_back(lower(n));
    maskNames(TextView<1>{bytes, 0}, plain);
    for (size_t base : {size_t(0), size_t(1)})
        if (bytes.size() > base)
            maskNames(TextView<2>{bytes, base}, plain);
}

std::string sanitize(std::string_view reportText, const std::vector<std::string>& secrets)
{
    Report r = parseReport(reportText);
    static const char* identifying[] = {"exe", "commandLine", "configDir", "machine", "scene", "workspace", "emergency.save"};
    for (Section& s : r.sections)
        std::erase_if(s.fields, [](const auto& f) { return std::find(std::begin(identifying), std::end(identifying), f.first) != std::end(identifying); });
    // Log lines and command arguments can name the user's nodes and files; the command names alone are kept.
    std::erase_if(r.sections, [](const Section& s) { return s.name == "log"; });
    for (Section& s : r.sections)
        if (s.name == "commands")
            for (std::string& line : s.lines)
                line = commandNameOnly(line);
    return redactPaths(replaceSecrets(renderReport(r), secrets));
}

#ifdef _WIN32
namespace
{
std::string envValue(const char* name)
{
    char buf[512];
    DWORD n = GetEnvironmentVariableA(name, buf, DWORD(std::size(buf)));
    return n && n < std::size(buf) ? std::string(buf, n) : std::string();
}

std::string readFile(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void addPart(std::string& body, const std::string& boundary, const std::string& name, const std::string& data, const char* fileName = nullptr)
{
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name + "\"";
    if (fileName)
        body += std::string("; filename=\"") + fileName + "\"\r\nContent-Type: application/octet-stream";
    body += "\r\n\r\n" + data + "\r\n";
}

bool post(const std::wstring& host, INTERNET_PORT port, const std::wstring& path, bool secure, const std::string& contentType,
          const std::string& body, std::string* response, std::string* error)
{
    auto fail = [&](const char* what) {
        if (error)
            *error = std::string(what) + " failed (" + std::to_string(GetLastError()) + ")";
        return false;
    };
    HINTERNET session = WinHttpOpen(L"lilacrash", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
        return fail("WinHttpOpen");
    WinHttpSetTimeouts(session, 10000, 10000, 30000, 30000);
    HINTERNET connect = WinHttpConnect(session, host.c_str(), port, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                     secure ? WINHTTP_FLAG_SECURE : 0)
                                : nullptr;
    bool ok = false;
    if (request)
    {
        std::wstring header = L"Content-Type: " + std::wstring(contentType.begin(), contentType.end());
        ok = WinHttpSendRequest(request, header.c_str(), DWORD(-1), const_cast<char*>(body.data()), DWORD(body.size()), DWORD(body.size()), 0) &&
             WinHttpReceiveResponse(request, nullptr);
        if (!ok)
            fail("sending");
        DWORD status = 0, size = sizeof(status);
        if (ok && WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                                      WINHTTP_NO_HEADER_INDEX))
        {
            std::string got;
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(request, &avail) && avail)
            {
                std::string chunk(avail, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(request, chunk.data(), avail, &read) || !read)
                    break;
                got.append(chunk.data(), read);
            }
            ok = status >= 200 && status < 300;
            if (response)
                *response = got;
            if (!ok && error)
                *error = "HTTP " + std::to_string(status) + ": " + got.substr(0, 200);
        }
        WinHttpCloseHandle(request);
    }
    else
    {
        fail("connecting");
    }
    if (connect)
        WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}
} // namespace

bool alreadySent(const fs::path& reportDir)
{
    std::error_code ec;
    return fs::exists(reportDir / ".sent", ec);
}

bool send(const fs::path& reportDir, std::string* eventId, std::string* error)
{
    fs::path dump = reportDir / "minidump.dmp";
    std::error_code ec;
    if (!fs::exists(dump, ec))
    {
        if (error)
            *error = "no minidump";
        return false;
    }
    std::string reportText = readText(reportDir / "report.txt");
    Report r = parseReport(reportText);
    const Section* app = r.find("app");
    std::string version = app ? app->get("version") : std::string();
    std::string build = app ? app->get("build") : std::string();

    json event = {{"release", "lila@" + (version.empty() ? std::string("unknown") : version)},
                  {"environment", build.find("dirty") != std::string::npos ? "development" : "production"},
                  {"tags", {{"build", build}}}};
    if (!build.empty())
        event["dist"] = build.substr(0, 64);

    const std::string boundary = "----lilacrash" + std::to_string(GetTickCount64());
    std::string body;
    const std::vector<std::string> names = {envValue("USERNAME"), envValue("COMPUTERNAME")};
    std::string dumpBytes = readFile(dump);
    maskUserNames(dumpBytes, names);
    addPart(body, boundary, "sentry", event.dump());
    addPart(body, boundary, "upload_file_minidump", dumpBytes, "minidump.dmp");
    addPart(body, boundary, "report.txt", sanitize(reportText, names), "report.txt");
    body += "--" + boundary + "--\r\n";

    std::string response;
    if (!post(kSentryHost, INTERNET_DEFAULT_HTTPS_PORT, kSentryPath, true, "multipart/form-data; boundary=" + boundary, body, &response, error))
        return false;
    json parsed = json::parse(response, nullptr, false);
    std::string id = parsed.is_object() ? parsed.value("id", std::string()) : response;
    std::erase_if(id, [](char c) { return !std::isxdigit(static_cast<unsigned char>(c)) && c != '-'; });
    writeTextAtomic(reportDir / ".sent", id);
    if (eventId)
        *eventId = id;
    return true;
}

bool postJson(const std::string& url, const std::string& body, std::string* error)
{
    std::wstring wide = widen(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts))
    {
        if (error)
            *error = "bad url";
        return false;
    }
    std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength + parts.dwExtraInfoLength);
    return post(host, parts.nPort, path.empty() ? L"/" : path, parts.nScheme == INTERNET_SCHEME_HTTPS, "application/json", body, nullptr, error);
}

bool sendCrashedSession(const fs::path& telemetryDir, unsigned long pid, std::string* error)
{
    const fs::path file = telemetryDir / kCrashEventsDir / (std::to_string(pid) + ".json");
    json pending = readJsonFile(file);
    if (!pending.is_object() || !pending["url"].is_string() || !pending["event"].is_object())
        return false;
    // Marked first: a Lila restarted during the send reads it too.
    pending[kCrashSeen] = true;
    writeJsonFile(file, pending);
    json batch = {{"batch", json::array({pending["event"]})}};
    if (!postJson(pending["url"].get<std::string>(), batch.dump(), error))
        return false;
    std::error_code ec;
    fs::remove(file, ec);
    fs::remove(telemetryDir / "sessions" / (std::to_string(pid) + ".json"), ec);
    return true;
}
#endif
} // namespace lila::crash::upload
