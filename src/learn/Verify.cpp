#include "learn/Verify.h"

#include "core/Aliases.h"
#include "core/Paths.h"
#include "learn/Checks.h"
#include "learn/Library.h"
#include "learn/Replay.h"
#include "learn/Tokens.h"
#include "ops/Command.h"

#include <algorithm>
#include <cstdio>
#include <format>
#include <set>

namespace lila::learn::verify
{
namespace fs = std::filesystem;

namespace
{
std::function<bool(const std::string&)>& actionResolver()
{
    static std::function<bool(const std::string&)> fn;
    return fn;
}

std::function<bool(const std::string&)>& extensionResolver()
{
    static std::function<bool(const std::string&)> fn;
    return fn;
}

void checkCommand(Report& r, const std::string& where, const std::string& name, const json* call)
{
    const CommandDef* def = ops::registry().find(name);
    if (!def)
    {
        if (std::optional<std::string> now = aliases::peek("command", name))
        {
            r.warnings.push_back(std::format("{}: command {} is now {}", where, name, *now));
            def = ops::registry().find(*now);
        }
    }
    if (!def)
    {
        r.problems.push_back(std::format("{}: no command {}", where, name));
        return;
    }
    if (!call || !call->is_object())
        return;
    for (auto& [key, v] : call->items())
    {
        if (key == "args")
            continue;
        bool found = false;
        for (const FlagDef& f : def->flags)
            found = found || f.name == key || (!f.shortName.empty() && f.shortName == key);
        if (found)
            continue;
        if (std::optional<std::string> now = aliases::peek("flag", def->name + "." + key))
            r.warnings.push_back(std::format("{}: {} flag {} is now {}", where, def->name, key, *now));
        else
            r.problems.push_back(std::format("{}: {} has no flag {}", where, def->name, key));
    }
}

void checkAction(Report& r, const std::string& where, const std::string& id, std::set<std::string>& unchecked)
{
    if (!actionResolver())
    {
        unchecked.insert(id);
        return;
    }
    if (actionResolver()(id))
        return;
    if (std::optional<std::string> now = aliases::peek("action", id); now && actionResolver()(*now))
        r.warnings.push_back(std::format("{}: action {} is now {}", where, id, *now));
    else
        r.problems.push_back(std::format("{}: no action {}", where, id));
}

void finish(Report& r)
{
    r.health = !r.problems.empty() ? "red" : !r.warnings.empty() ? "yellow" : "green";
}

std::vector<fs::path> packagesUnder(const fs::path& p)
{
    std::vector<fs::path> out;
    std::error_code ec;
    if (fs::exists(p / "lesson.json", ec))
        out.push_back(p);
    else if (fs::is_directory(p, ec))
        for (const auto& e : fs::directory_iterator(p, ec))
            if (e.is_directory() && fs::exists(e.path() / "lesson.json"))
                out.push_back(e.path());
    return out;
}
} // namespace

json Report::toJson() const
{
    return {{"lesson", lesson}, {"health", health}, {"problems", problems}, {"warnings", warnings}, {"steps", steps}, {"passed", passed}, {"ok", ok()}};
}

void setActionResolver(std::function<bool(const std::string&)> fn)
{
    actionResolver() = std::move(fn);
}

void setExtensionResolver(std::function<bool(const std::string&)> fn)
{
    extensionResolver() = std::move(fn);
}

Report health(const Lesson& l)
{
    Report r;
    r.lesson = l.id;
    r.steps = l.stepCount();
    std::set<std::string> unchecked;
    for (const std::string& ext : l.extensions)
        if (extensionResolver() && !extensionResolver()(ext))
            r.problems.push_back("needs the " + ext + " extension");
    for (const Chapter& c : l.chapters)
        for (const Step& s : c.steps)
        {
            const std::string where = "step " + s.id;
            for (const Call& call : s.solution)
            {
                std::string name = call.command;
                try
                {
                    const json upgraded = ops::upgradeCall(name, call.call.is_null() ? json::object() : call.call, call.version);
                    if (call.version != (ops::find(name) ? ops::find(name)->version : call.version))
                        r.warnings.push_back(std::format("{}: {} call upgraded from version {}", where, name, call.version));
                    checkCommand(r, where, call.command, &upgraded);
                }
                catch (const std::exception& e)
                {
                    r.problems.push_back(where + ": " + e.what());
                }
            }
            for (const Target& t : s.targets)
            {
                if (!t.accepted)
                    continue;
                if (t.kind == "action")
                    checkAction(r, where, t.id, unchecked);
                else if (t.kind == "command")
                    checkCommand(r, where, t.id.substr(0, t.id.find('.')), nullptr);
            }
            for (const tokens::Token& tok : tokens::parse(s.text))
                if (tok.kind == "action")
                    checkAction(r, where, tok.arg, unchecked);
                else if (tok.kind == "command")
                    checkCommand(r, where, tok.arg, nullptr);
            const std::vector<std::string> known = checks::types();
            for (const Check& ch : s.checks)
                if (ch.state == "accepted" && std::ranges::find(known, ch.type) == known.end())
                    r.problems.push_back(std::format("{}: unknown check type {}", where, ch.type));
            for (const std::string* cp : {&s.startCheckpoint, &s.endCheckpoint})
                if (!cp->empty() && !fs::exists(l.resolve(*cp)))
                    r.problems.push_back(std::format("{}: checkpoint {} is missing", where, *cp));
        }
    if (!unchecked.empty())
        r.warnings.push_back(std::format("{} action references not checked without the UI", unchecked.size()));
    finish(r);
    return r;
}

Report run(const Lesson& l)
{
    Report r = health(l);
    for (const Chapter& c : l.chapters)
        for (const Step& s : c.steps)
        {
            const std::string where = "step " + s.id + " (" + s.title + ")";
            if (!s.replayable())
            {
                // Checked on the author's own end scene: nothing to replay, but the checks must still fit it.
                try
                {
                    replay::openCheckpoint(l.resolve(s.endCheckpoint));
                }
                catch (const std::exception& e)
                {
                    r.problems.push_back(where + ": " + e.what());
                    continue;
                }
                r.warnings.push_back(where + ": checked on its end scene (" + s.extra.value("replayNote", std::string("interactive edits")) +
                                     " has no command to replay)");
                bool ok = true;
                for (const checks::Result& res : checks::evaluate(s, false, &l))
                    if (!res.pass)
                    {
                        ok = false;
                        r.problems.push_back(where + ": check " + res.id + " fails on the step's own end: " + res.detail);
                    }
                r.passed += ok ? 1 : 0;
                continue;
            }
            try
            {
                replay::openCheckpoint(l.resolve(s.startCheckpoint));
            }
            catch (const std::exception& e)
            {
                r.problems.push_back(where + ": " + e.what());
                continue;
            }
            std::string why;
            if (!replay::run(s.solution, nullptr, &why))
            {
                r.problems.push_back(where + ": " + why);
                continue;
            }
            bool ok = true;
            for (const checks::Result& res : checks::evaluate(s, false, &l))
                if (!res.pass)
                {
                    ok = false;
                    r.problems.push_back(where + ": check " + res.id + " failed: " + res.detail);
                }
            r.passed += ok ? 1 : 0;
        }
    finish(r);
    return r;
}

int cli(const std::vector<std::string>& extra)
{
    std::vector<Lesson> lessons;
    int failures = 0;
    for (const Lesson* l : library::all())
        if (l->source == "builtin" || l->source == "extension")
            lessons.push_back(*l);
    for (const std::string& p : extra)
    {
        const std::vector<fs::path> found = packagesUnder(paths::fromUtf8(p));
        if (found.empty())
        {
            std::printf("FAIL %s: no lesson package there\n", p.c_str());
            ++failures;
        }
        for (const fs::path& dir : found)
        {
            try
            {
                lessons.push_back(loadPackage(dir));
            }
            catch (const std::exception& e)
            {
                std::printf("FAIL %s: %s\n", paths::toUtf8(dir).c_str(), e.what());
                ++failures;
            }
        }
    }
    for (const std::string& p : library::problems())
    {
        std::printf("FAIL %s\n", p.c_str());
        ++failures;
    }
    for (const Lesson& l : lessons)
    {
        const Report r = run(l);
        std::printf("%s %s: %d of %d steps, health %s\n", r.ok() ? "ok  " : "FAIL", l.id.c_str(), r.passed, r.steps, r.health.c_str());
        for (const std::string& p : r.problems)
            std::printf("    %s\n", p.c_str());
        for (const std::string& w : r.warnings)
            std::printf("    note: %s\n", w.c_str());
        failures += r.ok() ? 0 : 1;
    }
    std::printf("%zu lessons verified, %d failed\n", lessons.size(), failures);
    std::fflush(stdout);
    return failures == 0 ? 0 : 1;
}
} // namespace lila::learn::verify
