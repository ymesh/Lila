#include "ui/Guide.h"

#include "core/ExtensionContext.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/TextMatch.h"
#include "ui/Actions.h"

#include <algorithm>
#include <fstream>

namespace lila::ui::guide
{
namespace
{
using json = nlohmann::json;

std::string str(const json& j, const char* key)
{
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::vector<std::string> strings(const json& j, const char* key)
{
    std::vector<std::string> out;
    auto it = j.find(key);
    if (it == j.end() || !it->is_array())
        return out;
    for (const json& v : *it)
        if (v.is_string())
            out.push_back(v.get<std::string>());
    return out;
}

std::vector<std::string> words(std::string_view text)
{
    std::vector<std::string> out;
    std::string cur;
    for (char c : textMatch::lower(text))
    {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            cur.push_back(c);
        else if (!cur.empty())
            out.push_back(std::exchange(cur, {}));
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

/**
 * A query word matches a text word it starts, or one that shares all but its last letter, so plurals and other endings
 * still match ("rocks" finds "rock", "ruins" finds "ruined").
 */
bool wordMatches(const std::string& query, const std::string& word)
{
    if (word.starts_with(query))
        return true;
    if (query.size() < 4)
        return false;
    const size_t shared = std::ranges::mismatch(query, word).in1 - query.begin();
    return shared >= 3 && shared + 1 >= query.size();
}

bool anyWord(const std::string& query, const std::vector<std::string>& in)
{
    return std::ranges::any_of(in, [&](const std::string& w) { return wordMatches(query, w); });
}
} // namespace

Registry<Area>& areas()
{
    static Registry<Area> r;
    return r;
}

Registry<Goal>& goals()
{
    static Registry<Goal> r;
    return r;
}

void addArea(Area area, std::string owner)
{
    std::string id = area.id;
    areas().put(std::move(id), std::move(area), std::move(owner));
}

void addGoal(Goal goal, std::string owner)
{
    std::string id = goal.id;
    goals().put(std::move(id), std::move(goal), std::move(owner));
}

uint64_t addArea(ext::Context& ctx, Area area)
{
    if (const std::string* owner = areas().ownerOf(area.id); owner && *owner != ctx.owner())
    {
        ctx.log(LogLevel::Error, "guide area '" + area.id + "' already belongs to " + *owner);
        return 0;
    }
    std::string id = area.id;
    addArea(std::move(area), ctx.owner());
    return ctx.track("guideArea:" + id, [id, own = ctx.owner()] {
        if (const std::string* o = areas().ownerOf(id); o && *o == own)
            areas().remove(id);
    });
}

uint64_t addGoal(ext::Context& ctx, Goal goal)
{
    if (const std::string* owner = goals().ownerOf(goal.id); owner && *owner != ctx.owner())
    {
        ctx.log(LogLevel::Error, "guide goal '" + goal.id + "' already belongs to " + *owner);
        return 0;
    }
    std::string id = goal.id;
    addGoal(std::move(goal), ctx.owner());
    return ctx.track("guideGoal:" + id, [id, own = ctx.owner()] {
        if (const std::string* o = goals().ownerOf(id); o && *o == own)
            goals().remove(id);
    });
}

std::vector<Area> parseAreas(const json& doc, std::vector<std::string>& errors)
{
    std::vector<Area> out;
    auto it = doc.find("areas");
    if (it == doc.end())
        return out;
    if (!it->is_array())
    {
        errors.push_back("\"areas\" is not a list");
        return out;
    }
    for (const json& a : *it)
    {
        if (!a.is_object() || str(a, "id").empty() || str(a, "title").empty())
        {
            errors.push_back("an area needs an id and a title");
            continue;
        }
        out.push_back({.id = str(a, "id"),
                       .title = str(a, "title"),
                       .icon = str(a, "icon"),
                       .layouts = strings(a, "layouts"),
                       .keywords = strings(a, "keywords"),
                       .order = a.value("order", 0)});
    }
    return out;
}

std::vector<Goal> parseGoals(const json& doc, std::vector<std::string>& errors)
{
    std::vector<Goal> out;
    auto it = doc.find("goals");
    if (it == doc.end())
        return out;
    if (!it->is_array())
    {
        errors.push_back("\"goals\" is not a list");
        return out;
    }
    for (const json& g : *it)
    {
        if (!g.is_object() || str(g, "id").empty() || str(g, "title").empty() || str(g, "area").empty())
        {
            errors.push_back("a goal needs an id, an area and a title");
            continue;
        }
        Goal goal{.id = str(g, "id"),
                  .area = str(g, "area"),
                  .title = str(g, "title"),
                  .summary = str(g, "summary"),
                  .keywords = strings(g, "keywords"),
                  .layout = str(g, "layout"),
                  .panel = str(g, "panel"),
                  .docs = str(g, "docs"),
                  .extension = str(g, "extension")};
        if (auto s = g.find("steps"); s != g.end() && s->is_array())
            for (const json& st : *s)
            {
                if (!st.is_object() || str(st, "action").empty())
                {
                    errors.push_back("goal '" + goal.id + "': a step needs an action");
                    continue;
                }
                goal.steps.push_back({.action = str(st, "action"),
                                      .label = str(st, "label"),
                                      .why = str(st, "why"),
                                      .docs = str(st, "docs"),
                                      .panel = str(st, "panel")});
            }
        if (goal.steps.empty())
        {
            errors.push_back("goal '" + goal.id + "' has no steps");
            continue;
        }
        out.push_back(std::move(goal));
    }
    return out;
}

std::vector<std::string> loadFile(const std::filesystem::path& file, const std::string& owner)
{
    std::vector<std::string> errors;
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return {paths::toUtf8(file) + ": can't be read"};
    json doc = json::parse(in, nullptr, false, true);
    if (doc.is_discarded() || !doc.is_object())
        return {paths::toUtf8(file) + ": not a JSON object"};
    std::vector<std::string> problems;
    for (Area& a : parseAreas(doc, problems))
        addArea(std::move(a), owner);
    for (Goal& g : parseGoals(doc, problems))
        addGoal(std::move(g), owner);
    for (std::string& p : problems)
        errors.push_back(paths::toUtf8(file.filename()) + ": " + p);
    return errors;
}

std::vector<std::string> loadDir(const std::filesystem::path& dir, const std::string& owner)
{
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec))
        if (e.is_regular_file() && e.path().extension() == ".json")
            files.push_back(e.path());
    std::ranges::sort(files);
    std::vector<std::string> errors;
    for (const auto& f : files)
        for (std::string& e : loadFile(f, owner))
            errors.push_back(std::move(e));
    return errors;
}

void loadBuiltins()
{
    for (const std::string& e : loadDir(paths::resourcesDir() / "guide"))
        log::write(LogLevel::Warning, "guide: " + e);
}

std::vector<const Area*> sortedAreas()
{
    std::vector<const Area*> out;
    for (const Area* a : areas().allInOrder())
        out.push_back(a);
    std::ranges::stable_sort(out, [](const Area* a, const Area* b) { return a->order < b->order; });
    return out;
}

std::vector<const Goal*> goalsIn(const std::string& area)
{
    std::vector<const Goal*> out;
    for (const Goal* g : goals().allInOrder())
        if (g->area == area)
            out.push_back(g);
    return out;
}

std::string areaForLayout(const std::string& layout)
{
    for (const Area* a : sortedAreas())
        if (std::ranges::find(a->layouts, layout) != a->layouts.end())
            return a->id;
    return {};
}

int score(const Goal& goal, std::string_view query, const Area* areaOf)
{
    const std::vector<std::string> terms = words(query);
    if (terms.empty())
        return 0;
    const std::vector<std::string> title = words(goal.title);
    std::vector<std::string> keywords;
    for (const std::string& k : goal.keywords)
        for (std::string& w : words(k))
            keywords.push_back(std::move(w));
    std::vector<std::string> area;
    if (areaOf)
    {
        area = words(areaOf->title);
        for (const std::string& k : areaOf->keywords)
            for (std::string& w : words(k))
                area.push_back(std::move(w));
    }
    std::vector<std::string> body = words(goal.summary);
    for (const Step& s : goal.steps)
        for (std::string& w : words(stepLabel(s) + " " + s.why))
            body.push_back(std::move(w));
    int total = 0;
    for (const std::string& t : terms)
    {
        if (anyWord(t, title))
            total += 10;
        else if (anyWord(t, keywords))
            total += 8;
        else if (anyWord(t, area))
            total += 4;
        else if (anyWord(t, body))
            total += 2;
        else
            return 0;
    }
    return total;
}

std::vector<const Goal*> search(std::string_view query)
{
    std::vector<std::pair<int, const Goal*>> hits;
    for (const Goal* g : goals().allInOrder())
    {
        if (int s = score(*g, query, areas().find(g->area)))
            hits.emplace_back(s, g);
    }
    std::ranges::stable_sort(hits, [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<const Goal*> out;
    for (auto& [s, g] : hits)
        out.push_back(g);
    return out;
}

std::string stepLabel(const Step& step)
{
    if (!step.label.empty())
        return step.label;
    if (const Action* a = actions::find(step.action))
    {
        // Menu labels end in "..." when they open a dialog; a step names the tool.
        std::string label = a->label;
        while (label.ends_with('.'))
            label.pop_back();
        return label;
    }
    return step.action;
}

std::vector<std::string> missingActions(const Goal& goal)
{
    std::vector<std::string> out;
    for (const Step& s : goal.steps)
        if (!actions::find(s.action))
            out.push_back(s.action);
    return out;
}
} // namespace lila::ui::guide
