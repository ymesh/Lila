#include "learn/Lesson.h"

#include "core/Paths.h"

#include <cctype>
#include <format>
#include <fstream>
#include <stdexcept>

namespace lila::learn
{
namespace fs = std::filesystem;

namespace
{
json readJsonFile(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in)
        throw std::runtime_error("can't read " + paths::toUtf8(file));
    try
    {
        return json::parse(in);
    }
    catch (const json::exception& e)
    {
        throw std::runtime_error(paths::toUtf8(file) + ": " + e.what());
    }
}

void writeJsonFile(const fs::path& file, const json& doc)
{
    fs::create_directories(file.parent_path());
    const fs::path tmp = file.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        if (!out)
            throw std::runtime_error("can't write " + paths::toUtf8(file));
        out << doc.dump(2) << '\n';
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);
    if (ec)
        throw std::runtime_error("can't write " + paths::toUtf8(file) + ": " + ec.message());
}

/** The keys a struct reads itself; the rest go to `extra` so a newer file survives a round trip. */
json leftovers(const json& j, std::initializer_list<const char*> known)
{
    json extra = json::object();
    for (auto& [k, v] : j.items())
    {
        bool seen = false;
        for (const char* key : known)
            seen = seen || k == key;
        if (!seen)
            extra[k] = v;
    }
    return extra;
}

std::string str(const json& j, const char* key)
{
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

Step parseStep(const json& j, const json& text)
{
    Step s;
    s.id = str(j, "id");
    if (s.id.empty())
        throw std::runtime_error("a step has no id");
    s.title = str(j, "title");
    s.text = str(j, "text");
    if (j.contains("hints") && j["hints"].is_array())
        for (const json& h : j["hints"])
            if (h.is_string())
                s.hints.push_back(h);
    // Text in strings/<locale>.json wins over any inline text.
    if (text.is_object())
    {
        s.title = text.value("title", s.title);
        s.text = text.value("text", s.text);
        if (text.contains("hints") && text["hints"].is_array())
        {
            s.hints.clear();
            for (const json& h : text["hints"])
                if (h.is_string())
                    s.hints.push_back(h);
        }
    }
    for (const json& t : j.value("targets", json::array()))
        s.targets.push_back(Target::fromJson(t));
    for (const json& c : j.value("checks", json::array()))
        s.checks.push_back(Check::fromJson(c));
    for (const json& c : j.value("solution", json::array()))
        s.solution.push_back(Call::fromJson(c));
    s.startCheckpoint = str(j, "start");
    s.endCheckpoint = str(j, "end");
    s.startTime = j.value("startTime", 0.0);
    s.endTime = j.value("endTime", 0.0);
    s.extra = leftovers(j, {"id", "title", "text", "hints", "targets", "checks", "solution", "start", "end", "startTime", "endTime"});
    return s;
}

json stepJson(const Step& s)
{
    json j = s.extra;
    j["id"] = s.id;
    json targets = json::array(), checks = json::array(), solution = json::array();
    for (const Target& t : s.targets)
        targets.push_back(t.toJson());
    for (const Check& c : s.checks)
        checks.push_back(c.toJson());
    for (const Call& c : s.solution)
        solution.push_back(c.toJson());
    j["targets"] = targets;
    j["checks"] = checks;
    j["solution"] = solution;
    j["start"] = s.startCheckpoint;
    j["end"] = s.endCheckpoint;
    j["startTime"] = s.startTime;
    j["endTime"] = s.endTime;
    return j;
}

uint64_t fnv1a(std::string_view s)
{
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s)
    {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}
} // namespace

json Target::toJson() const
{
    json j = {{"kind", kind}, {"id", id}, {"accepted", accepted}};
    if (!label.empty())
        j["label"] = label;
    return j;
}

Target Target::fromJson(const json& j)
{
    Target t;
    t.kind = str(j, "kind");
    t.id = str(j, "id");
    t.label = str(j, "label");
    t.accepted = j.value("accepted", true);
    return t;
}

json Check::toJson() const
{
    return {{"id", id}, {"type", type}, {"params", params}, {"state", state}};
}

Check Check::fromJson(const json& j)
{
    Check c;
    c.id = str(j, "id");
    c.type = str(j, "type");
    c.params = j.value("params", json::object());
    c.state = j.value("state", std::string("accepted"));
    return c;
}

json Call::toJson() const
{
    json j = {{"command", command}, {"call", call}, {"time", time}};
    if (!source.empty())
        j["source"] = source;
    if (version != 1)
        j["v"] = version;
    return j;
}

Call Call::fromJson(const json& j)
{
    Call c;
    c.command = str(j, "command");
    c.call = j.value("call", json::object());
    c.time = j.value("time", 0.0);
    c.source = str(j, "source");
    c.version = j.value("v", 1);
    return c;
}

int Lesson::stepCount() const
{
    int n = 0;
    for (const Chapter& c : chapters)
        n += int(c.steps.size());
    return n;
}

const Step* Lesson::findStep(const std::string& stepId, int* chapter, int* index) const
{
    return const_cast<Lesson*>(this)->findStep(stepId, chapter, index);
}

Step* Lesson::findStep(const std::string& stepId, int* chapter, int* index)
{
    for (int c = 0; c < int(chapters.size()); ++c)
        for (int i = 0; i < int(chapters[c].steps.size()); ++i)
            if (chapters[c].steps[i].id == stepId)
            {
                if (chapter)
                    *chapter = c;
                if (index)
                    *index = i;
                return &chapters[c].steps[i];
            }
    return nullptr;
}

fs::path Lesson::resolve(const std::string& stored) const
{
    if (stored.empty())
        return {};
    fs::path p = paths::fromUtf8(stored);
    if (p.is_absolute() || root.empty())
        return p;
    return root / p;
}

json upgrade(json doc, std::vector<std::string>* notes)
{
    if (!doc.is_object())
        throw std::runtime_error("lesson.json is not an object");
    const int format = doc.value("format", 0);
    if (format > kFormatVersion)
        throw std::runtime_error(std::format("lesson format {} is newer than this Lila reads ({}); update Lila", format, kFormatVersion));
    // Format 0: one flat "steps" list and no chapters.
    if (format == 0)
    {
        json chapter = {{"id", "main"}, {"title", doc.value("title", std::string("Lesson"))}, {"steps", doc.value("steps", json::array())}};
        doc.erase("steps");
        doc["chapters"] = json::array({chapter});
        doc["format"] = 1;
        if (notes)
            notes->push_back("format 0 -> 1: steps moved into one chapter");
    }
    return doc;
}

Lesson parse(const json& input, const json& strings)
{
    json doc = upgrade(input);
    Lesson l;
    l.format = doc.value("format", kFormatVersion);
    l.id = str(doc, "id");
    if (!validId(l.id))
        throw std::runtime_error("lesson id '" + l.id + "' is not valid (lowercase letters, digits, '-', '_' and '.')");
    l.version = doc.value("version", std::string("1.0.0"));
    l.title = str(doc, "title");
    l.summary = str(doc, "summary");
    l.author = str(doc, "author");
    l.licence = str(doc, "licence");
    l.minLila = str(doc, "minLila");
    l.testedWith = str(doc, "testedWith");
    l.minutes = doc.value("minutes", 0);
    l.thumbnail = str(doc, "thumbnail");
    for (const json& e : doc.value("extensions", json::array()))
        if (e.is_string())
            l.extensions.push_back(e);
    const json stepText = strings.is_object() ? strings.value("steps", json::object()) : json::object();
    const json chapterText = strings.is_object() ? strings.value("chapters", json::object()) : json::object();
    if (strings.is_object())
    {
        l.title = strings.value("title", l.title);
        l.summary = strings.value("summary", l.summary);
    }
    for (const json& cj : doc.value("chapters", json::array()))
    {
        Chapter c;
        c.id = str(cj, "id");
        if (c.id.empty())
            throw std::runtime_error("a chapter has no id");
        c.title = chapterText.value(c.id, str(cj, "title"));
        for (const json& sj : cj.value("steps", json::array()))
        {
            const std::string sid = str(sj, "id");
            c.steps.push_back(parseStep(sj, stepText.value(sid, json())));
        }
        c.extra = leftovers(cj, {"id", "title", "steps"});
        l.chapters.push_back(std::move(c));
    }
    l.extra = leftovers(doc, {"format", "id", "version", "title", "summary", "author", "licence", "minLila", "testedWith", "minutes",
                              "thumbnail", "extensions", "chapters"});
    return l;
}

json toJson(const Lesson& l)
{
    json doc = l.extra;
    doc["format"] = kFormatVersion;
    doc["id"] = l.id;
    doc["version"] = l.version;
    doc["title"] = l.title;
    doc["summary"] = l.summary;
    doc["author"] = l.author;
    doc["licence"] = l.licence;
    doc["minLila"] = l.minLila;
    doc["testedWith"] = l.testedWith;
    doc["minutes"] = l.minutes;
    doc["thumbnail"] = l.thumbnail;
    doc["extensions"] = l.extensions;
    json chapters = json::array();
    for (const Chapter& c : l.chapters)
    {
        json cj = c.extra;
        cj["id"] = c.id;
        json steps = json::array();
        for (const Step& s : c.steps)
            steps.push_back(stepJson(s));
        cj["steps"] = steps;
        chapters.push_back(cj);
    }
    doc["chapters"] = chapters;
    return doc;
}

json stringsJson(const Lesson& l)
{
    json steps = json::object(), chapters = json::object();
    for (const Chapter& c : l.chapters)
    {
        chapters[c.id] = c.title;
        for (const Step& s : c.steps)
            steps[s.id] = {{"title", s.title}, {"text", s.text}, {"hints", s.hints}};
    }
    return {{"title", l.title}, {"summary", l.summary}, {"chapters", chapters}, {"steps", steps}};
}

Lesson loadPackage(const fs::path& dir, const std::string& locale)
{
    json doc = readJsonFile(dir / "lesson.json");
    json strings;
    fs::path text = dir / "strings" / (locale + ".json");
    if (!fs::exists(text))
        text = dir / "strings" / "en.json";
    if (fs::exists(text))
        strings = readJsonFile(text);
    Lesson l = parse(doc, strings);
    l.root = dir;
    return l;
}

void writePackage(const Lesson& lesson, const fs::path& dir)
{
    writeJsonFile(dir / "lesson.json", toJson(lesson));
    writeJsonFile(dir / "strings" / "en.json", stringsJson(lesson));
}

std::string stepHash(const Step& s)
{
    json j = {{"text", s.text}, {"title", s.title}};
    json checks = json::array();
    for (const Check& c : s.checks)
        if (c.state == "accepted")
            checks.push_back({c.type, c.params});
    j["checks"] = checks;
    return std::format("{:016x}", fnv1a(j.dump()));
}

bool validId(const std::string& id)
{
    if (id.empty() || id.size() > 128 || !std::islower(static_cast<unsigned char>(id[0])))
        return false;
    for (char c : id)
        if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.'))
            return false;
    return true;
}

std::string idFromTitle(const std::string& title)
{
    std::string id;
    for (char c : title)
    {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u))
            id += char(std::tolower(u));
        else if (!id.empty() && id.back() != '-')
            id += '-';
    }
    while (!id.empty() && id.back() == '-')
        id.pop_back();
    while (!id.empty() && !std::islower(static_cast<unsigned char>(id[0])))
        id.erase(id.begin());
    return id.empty() ? "lesson" : id;
}
} // namespace lila::learn
