// lila-mcp: a stdio MCP server that forwards every message to the running Lila's HTTP MCP server. It is for agents that can
// only start a local process: it reads the address and token from Lila's mcp.json, so the agent's config holds no secret.
// lila-mcp --headless [lilabatch options] starts its own windowless Lila instead and stops it on exit, so each agent
// session gets a Lila of its own.

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

#include <random>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
namespace fs = std::filesystem;
using json = nlohmann::json;

fs::path envPath(const char* name)
{
    const char* v = std::getenv(name);
    return v && *v ? fs::path(v) : fs::path();
}

/** Same rules as Lila's paths::userConfigDir. */
fs::path configDir()
{
    if (fs::path over = envPath("LILA_CONFIG_DIR"); !over.empty())
        return over;
#ifdef _WIN32
    return envPath("APPDATA") / "Lila";
#elif defined(__APPLE__)
    return envPath("HOME") / "Library" / "Application Support" / "Lila";
#else
    fs::path base = envPath("XDG_CONFIG_HOME");
    return (base.empty() ? envPath("HOME") / ".config" : base) / "Lila";
#endif
}

struct Target
{
    std::string host;
    int port = 0;
    std::string path;
    std::string token;
};

/** The headless Lila this bridge started, when it runs with --headless. */
std::optional<std::pair<std::string, std::string>> gHeadless; // url, token

std::optional<Target> parseTarget(const std::string& url, const std::string& token, std::string& why);

/** Read on every message, so a Lila restarted on another port is found without restarting the agent. */
std::optional<Target> readTarget(std::string& why)
{
    if (gHeadless)
        return parseTarget(gHeadless->first, gHeadless->second, why);
    std::ifstream in(configDir() / "mcp.json", std::ios::binary);
    json info = in ? json::parse(in, nullptr, false) : json();
    if (!info.is_object() || !info.contains("url") || !info["url"].is_string())
    {
        why = "Lila's MCP server has never run on this computer. Start Lila and turn on its MCP server (status bar MCP button).";
        return std::nullopt;
    }
    return parseTarget(info["url"].get<std::string>(), info.value("token", ""), why);
}

std::optional<Target> parseTarget(const std::string& url, const std::string& token, std::string& why)
{
    const std::string scheme = "http://";
    size_t hostStart = url.starts_with(scheme) ? scheme.size() : 0;
    size_t colon = url.find(':', hostStart);
    size_t slash = url.find('/', hostStart);
    if (colon == std::string::npos || slash == std::string::npos || colon > slash)
    {
        why = "Lila's mcp.json has an address this helper cannot read: " + url;
        return std::nullopt;
    }
    Target t;
    t.host = url.substr(hostStart, colon - hostStart);
    t.port = std::atoi(url.substr(colon + 1, slash - colon - 1).c_str());
    t.path = url.substr(slash);
    t.token = token;
    return t;
}

std::string randomToken()
{
    std::random_device rd;
    std::string out;
    for (int i = 0; i < 32; ++i)
        out += "0123456789abcdef"[rd() % 16];
    return out;
}

#ifdef _WIN32
fs::path selfDir()
{
    std::wstring buf(MAX_PATH, L'\0');
    buf.resize(GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size())));
    return fs::path(buf).parent_path();
}

std::wstring quoteArg(const std::wstring& a)
{
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos)
        return a;
    std::wstring out = L"\"";
    for (size_t i = 0; i < a.size(); ++i)
    {
        size_t slashes = 0;
        while (i < a.size() && a[i] == L'\\')
            ++slashes, ++i;
        if (i == a.size())
            out.append(slashes * 2, L'\\');
        else if (a[i] == L'"')
            out.append(slashes * 2 + 1, L'\\'), out += L'"';
        else
            out.append(slashes, L'\\'), out += a[i];
    }
    return out + L"\"";
}
#endif

/**
 * Starts lilabatch --mcp 0 beside this executable and waits for the address it prints. The child is tied to this
 * process (a kill-on-close job on Windows, a parent-death check elsewhere), so it never outlives the agent.
 */
bool startHeadless(const std::vector<std::string>& extra, std::string& why)
{
    const std::string token = randomToken();
#ifdef _WIN32
    SetEnvironmentVariableA("LILA_MCP_TOKEN", token.c_str());
    std::wstring cmd = quoteArg((selfDir() / L"lilabatch.exe").wstring()) + L" --quiet --mcp 0";
    for (const std::string& a : extra)
        cmd += L" " + quoteArg(fs::path(a).wstring());
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    // Static: the reader thread outlives this function.
    static HANDLE readOut = nullptr;
    HANDLE writeOut = nullptr;
    if (!CreatePipe(&readOut, &writeOut, &sa, 0))
        return why = "lila-mcp: could not create a pipe", false;
    SetHandleInformation(readOut, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writeOut;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi))
    {
        CloseHandle(readOut);
        CloseHandle(writeOut);
        return why = "lila-mcp: could not start lilabatch beside it (" + std::to_string(GetLastError()) + ")", false;
    }
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(writeOut);
    // The job handle stays open for this process's life; closing it at exit kills lilabatch.
    auto readLine = [&](std::string& line) {
        line.clear();
        char c;
        DWORD n;
        while (ReadFile(readOut, &c, 1, &n, nullptr) && n == 1)
        {
            if (c == '\n')
                return true;
            if (c != '\r')
                line += c;
        }
        return !line.empty();
    };
#else
    setenv("LILA_MCP_TOKEN", token.c_str(), 1);
    int fds[2];
    if (pipe(fds) != 0)
        return why = "lila-mcp: could not create a pipe", false;
    char self[4096] = {};
    ssize_t len = readlink("/proc/self/exe", self, sizeof(self) - 1);
    const fs::path exe = (len > 0 ? fs::path(std::string(self, size_t(len))).parent_path() : fs::path(".")) / "lilabatch";
    const pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0)
    {
        dup2(fds[1], 1);
        close(fds[0]);
        // Leave when the agent's bridge goes.
        if (fork() == 0)
        {
            while (getppid() != 1 && kill(parent, 0) == 0)
                sleep(1);
            kill(0, SIGTERM);
            _exit(0);
        }
        std::vector<std::string> args{exe.string(), "--quiet", "--mcp", "0"};
        args.insert(args.end(), extra.begin(), extra.end());
        std::vector<char*> argv;
        for (std::string& a : args)
            argv.push_back(a.data());
        argv.push_back(nullptr);
        setpgid(0, 0);
        execv(exe.c_str(), argv.data());
        _exit(127);
    }
    close(fds[1]);
    static FILE* out = nullptr;
    out = fdopen(fds[0], "r");
    auto readLine = [&](std::string& line) {
        line.clear();
        for (int c; (c = std::fgetc(out)) != EOF;)
        {
            if (c == '\n')
                return true;
            line += char(c);
        }
        return !line.empty();
    };
#endif
    const std::string ready = "mcp: listening on ";
    for (std::string line; readLine(line);)
        if (line.starts_with(ready))
        {
            gHeadless = {line.substr(ready.size()), token};
            // Keep reading so the child never blocks on a full pipe.
            std::thread([readLine]() mutable {
                for (std::string rest; readLine(rest);)
                {
                }
            }).detach();
            return true;
        }
    return why = "lila-mcp: the headless Lila exited before its MCP server started", false;
}

std::mutex outMutex;

void emit(const json& msg)
{
    std::scoped_lock lock(outMutex);
    std::cout << msg.dump(-1, ' ', false, json::error_handler_t::replace) << '\n' << std::flush;
}

void emitError(const json& id, const std::string& message)
{
    emit({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32000}, {"message", message}}}});
}

/** Emits each complete event's data in buffer and leaves the unfinished tail. */
void drainEvents(std::string& buffer)
{
    for (size_t end; (end = buffer.find("\n\n")) != std::string::npos;)
    {
        std::istringstream event(buffer.substr(0, end));
        buffer.erase(0, end + 2);
        std::string data;
        for (std::string line; std::getline(event, line);)
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.starts_with("data:"))
                data += line.substr(line.size() > 5 && line[5] == ' ' ? 6 : 5);
        }
        if (json msg = json::parse(data, nullptr, false); !data.empty() && !msg.is_discarded())
            emit(msg);
    }
}

void forward(const std::string& line)
{
    json msg = json::parse(line, nullptr, false);
    if (msg.is_discarded())
    {
        emit({{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32700}, {"message", "parse error"}}}});
        return;
    }
    // Only a request (method and id) is owed an answer when Lila cannot be reached.
    const bool request = msg.is_object() && msg.contains("method") && msg.contains("id");
    const json id = request ? msg["id"] : json();

    std::string why;
    std::optional<Target> target = readTarget(why);
    if (!target)
    {
        if (request)
            emitError(id, why);
        return;
    }

    httplib::Client client(target->host, target->port);
    client.set_connection_timeout(5);
    client.set_read_timeout(24 * 3600);

    httplib::Request req;
    req.method = "POST";
    req.path = target->path;
    req.body = line;
    req.set_header("Content-Type", "application/json");
    req.set_header("Accept", "application/json, text/event-stream");
    req.set_header("Authorization", "Bearer " + target->token);

    bool stream = false;
    int status = 0;
    std::string buffer;
    req.response_handler = [&](const httplib::Response& r) {
        status = r.status;
        stream = r.get_header_value("Content-Type").find("text/event-stream") != std::string::npos;
        return true;
    };
    req.content_receiver = [&](const char* data, size_t size, uint64_t, uint64_t) {
        buffer.append(data, size);
        if (stream && status == 200)
            drainEvents(buffer);
        return true;
    };

    httplib::Result res = client.send(req);
    if (!res)
    {
        if (request)
            emitError(id, "Lila isn't running or its MCP server is off (status bar MCP button).");
        return;
    }
    if (status == 401)
    {
        if (request)
            emitError(id, "Lila refused the token. Restart the agent, and if that doesn't help, restart Lila.");
        return;
    }
    if (status == 202 || buffer.empty())
        return;
    if (stream)
    {
        buffer += "\n\n";
        drainEvents(buffer);
        return;
    }
    json reply = json::parse(buffer, nullptr, false);
    if (!reply.is_discarded())
        emit(reply);
    else if (request)
        emitError(id, "Lila answered with HTTP " + std::to_string(status));
}
} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (argc > 1 && std::string(argv[1]) == "--headless")
    {
        std::string why;
        if (!startHeadless(std::vector<std::string>(argv + 2, argv + argc), why))
        {
            std::cerr << why << '\n';
            return 1;
        }
    }
    std::mutex m;
    std::condition_variable done;
    std::atomic<int> inFlight = 0;
    // Each message on its own thread: a long tool call must not hold up a ping or a cancellation behind it.
    for (std::string line; std::getline(std::cin, line);)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos)
            continue;
        ++inFlight;
        std::thread([line, &inFlight, &m, &done] {
            forward(line);
            std::scoped_lock lock(m);
            --inFlight;
            done.notify_all();
        }).detach();
    }
    std::unique_lock lock(m);
    done.wait(lock, [&] { return inFlight == 0; });
    return 0;
}
