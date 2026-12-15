#include "learn/Replay.h"

#include "core/Paths.h"
#include "io/SceneFile.h"
#include "ops/Command.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <fstream>

namespace lila::learn::replay
{
namespace fs = std::filesystem;

namespace
{
std::string defaultAuthor()
{
    for (const char* var : {"LILA_AUTHOR", "USERNAME", "USER"})
        if (const char* v = std::getenv(var); v && *v)
            return v;
    return "me";
}

fs::path layerFile(const fs::path& recording, const std::string& author)
{
    std::string safe;
    for (char c : author)
        safe += std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ? c : '_';
    return recording / "annotations" / (safe + ".json");
}

json readLayer(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return {{"format", 1}, {"notes", json::array()}};
    try
    {
        return json::parse(in);
    }
    catch (const std::exception&)
    {
        return {{"format", 1}, {"notes", json::array()}};
    }
}

void writeLayer(const fs::path& file, const json& doc)
{
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary) << doc.dump(2) << '\n';
}
} // namespace

std::vector<Note> notes(const fs::path& recording)
{
    std::vector<Note> out;
    std::error_code ec;
    if (!fs::is_directory(recording / "annotations", ec))
        return out;
    for (const auto& e : fs::directory_iterator(recording / "annotations", ec))
    {
        if (e.path().extension() != ".json")
            continue;
        const json doc = readLayer(e.path());
        const std::string author = doc.value("author", paths::toUtf8(e.path().stem()));
        for (const json& n : doc.value("notes", json::array()))
            out.push_back({n.value("t", 0.0), n.value("text", std::string()), author, n.value("date", std::string())});
    }
    std::ranges::sort(out, [](const Note& a, const Note& b) { return a.time < b.time; });
    return out;
}

Note addNote(const fs::path& recording, double time, const std::string& text, std::string author)
{
    if (author.empty())
        author = defaultAuthor();
    const fs::path file = layerFile(recording, author);
    json doc = readLayer(file);
    doc["format"] = 1;
    doc["author"] = author;
    const std::string date = std::format("{:%F}", std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()));
    doc["notes"].push_back({{"t", time}, {"text", text}, {"date", date}});
    writeLayer(file, doc);
    return {time, text, author, date};
}

bool removeNote(const fs::path& recording, double time, std::string author)
{
    if (author.empty())
        author = defaultAuthor();
    const fs::path file = layerFile(recording, author);
    json doc = readLayer(file);
    json kept = json::array();
    bool removed = false;
    for (const json& n : doc.value("notes", json::array()))
        if (!removed && std::abs(n.value("t", -1.0) - time) < 1e-3)
            removed = true;
        else
            kept.push_back(n);
    if (removed)
    {
        doc["notes"] = kept;
        writeLayer(file, doc);
    }
    return removed;
}

int Recording::checkpointAt(double t) const
{
    int best = -1;
    for (int i = 0; i < int(checkpoints.size()); ++i)
        if (checkpoints[i].time <= t + 1e-9)
            best = i;
    return best;
}

std::vector<Call> Recording::commandsBetween(double from, double to, bool includeAgent) const
{
    std::vector<Call> out;
    for (const json& e : events)
    {
        if (e.value("type", std::string()) != "command")
            continue;
        const double t = e.value("t", 0.0);
        if (t <= from || t > to)
            continue;
        const std::string source = e.value("source", std::string());
        if (!includeAgent && source == "agent")
            continue;
        Call c{e.value("command", std::string()), e.value("call", json::object()), t, source};
        c.version = e.value("v", 1);
        c.amends = e.value("amends", false);
        out.push_back(std::move(c));
    }
    return out;
}

Recording load(const fs::path& dir)
{
    Recording r;
    r.dir = dir;
    std::ifstream m(dir / "recording.json", std::ios::binary);
    if (m)
    {
        try
        {
            r.manifest = json::parse(m);
        }
        catch (const std::exception& e)
        {
            throw std::runtime_error(paths::toUtf8(dir / "recording.json") + ": " + e.what());
        }
    }
    std::ifstream in(dir / "journal.jsonl", std::ios::binary);
    if (!in)
        throw std::runtime_error("no journal in " + paths::toUtf8(dir));
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty())
            continue;
        try
        {
            r.events.push_back(json::parse(line));
        }
        catch (const std::exception&)
        {
            // A recording cut short by a crash ends in a partial line; everything before it is good.
            break;
        }
    }
    for (const json& e : r.events)
    {
        r.duration = std::max(r.duration, e.value("t", 0.0));
        if (e.value("type", std::string()) == "checkpoint")
            r.checkpoints.push_back({e.value("file", std::string()), e.value("t", 0.0), e.value("reason", std::string()), e.value("marker", -1),
                                     e.value("note", std::string()), e.value("summary", json())});
    }
    r.duration = std::max(r.duration, r.manifest.value("duration", 0.0));
    return r;
}

void openCheckpoint(const fs::path& file)
{
    if (!fs::exists(file))
        throw std::runtime_error("checkpoint missing: " + paths::toUtf8(file));
    io::load(file);
    io::setCurrentPath({});
}

bool run(const std::vector<Call>& calls, int* failedAt, std::string* err)
{
    for (int i = 0; i < int(calls.size()); ++i)
    {
        try
        {
            std::string name = calls[i].command;
            const json call = ops::upgradeCall(name, calls[i].call.is_null() ? json::object() : calls[i].call, calls[i].version);
            ops::execute(name, call, CallSource::Script);
        }
        catch (const std::exception& e)
        {
            if (failedAt)
                *failedAt = i;
            if (err)
                *err = std::format("{} failed: {}", calls[i].command, e.what());
            return false;
        }
    }
    return true;
}

bool seek(const Recording& rec, double t, std::string* err)
{
    const int cp = rec.checkpointAt(t);
    if (cp < 0)
    {
        if (err)
            *err = "the recording has no checkpoint before that time";
        return false;
    }
    openCheckpoint(rec.dir / paths::fromUtf8(rec.checkpoints[cp].file));
    return run(rec.commandsBetween(rec.checkpoints[cp].time, t), nullptr, err);
}
} // namespace lila::learn::replay
