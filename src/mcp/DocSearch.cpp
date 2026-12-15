#include "mcp/DocSearch.h"

#include "core/Profile.h"
#include "mcp/McpServer.h"
#include "ops/Command.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace lila::mcp
{
namespace
{
struct Chunk
{
    std::string ref;     // "command polyBevel" or "guide modeling > Bevel"
    std::string text;    // what is shown
    std::map<std::string, int> terms;
    size_t length = 0;
};

/** Lowercase words, with camelCase names split as well as kept whole: polyBevel gives polybevel, poly and bevel. */
std::vector<std::string> words(const std::string& s)
{
    std::vector<std::string> out;
    std::string word, part;
    auto flushPart = [&] {
        if (part.size() > 1)
            out.push_back(part);
        part.clear();
    };
    auto flushWord = [&] {
        flushPart();
        if (word.size() > 1)
            out.push_back(word);
        word.clear();
    };
    for (size_t i = 0; i < s.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isalnum(c))
        {
            flushWord();
            continue;
        }
        if (std::isupper(c) && i > 0 && std::islower(static_cast<unsigned char>(s[i - 1])))
            flushPart();
        word += char(std::tolower(c));
        part += char(std::tolower(c));
    }
    flushWord();
    // A camelCase word adds its parts; a plain word would appear twice.
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void addChunk(std::vector<Chunk>& index, std::string ref, std::string text, const std::string& indexed)
{
    Chunk c{.ref = std::move(ref), .text = std::move(text)};
    for (const std::string& w : words(indexed))
        ++c.terms[w];
    // words() keeps each word once per chunk; weight the ref's own words so a command's name counts most.
    for (const std::string& w : words(c.ref))
        c.terms[w] += 3;
    c.length = c.terms.size();
    index.push_back(std::move(c));
}

/** Guide text split at its headings, each section a chunk under "guide <topic> > <heading>". */
void addGuide(std::vector<Chunk>& index, const std::string& topic, const std::string& text)
{
    std::string heading = topic, body;
    auto flush = [&] {
        if (body.find_first_not_of(" \n\r\t") != std::string::npos)
            addChunk(index, "guide " + topic + " > " + heading, body, heading + " " + body);
        body.clear();
    };
    size_t pos = 0;
    while (pos < text.size())
    {
        size_t end = text.find('\n', pos);
        std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? text.size() : end + 1;
        if (line.starts_with("#"))
        {
            flush();
            heading = line.substr(line.find_first_not_of("# "));
        }
        else
            body += line + "\n";
    }
    flush();
}

std::vector<Chunk> buildIndex()
{
    LILA_ZONE();

    std::vector<Chunk> index;
    for (const CommandDef* d : ops::all())
    {
        std::string flags;
        for (const FlagDef& f : d->flags)
            flags += " " + f.name + " " + f.doc;
        const std::string signature = d->name + (d->positionalDoc.empty() ? "" : "(" + d->positionalDoc + ")");
        addChunk(index, "command " + d->name, signature + ": " + d->doc, d->name + " " + d->doc + flags);
    }
    for (const char* prefix : {"lila://guide/", "lila://examples/"})
        for (const Resource& r : Server::get().resources(prefix))
            addGuide(index, r.uri.substr(std::string(prefix).size()), r.read());
    return index;
}

const std::vector<Chunk>& index()
{
    static std::vector<Chunk> cached;
    static size_t key = 0;
    // Rebuilt when extensions add or remove commands or guides.
    const size_t now = ops::all().size() * 1000 + Server::get().resources("lila://").size();
    if (cached.empty() || now != key)
    {
        cached = buildIndex();
        key = now;
    }
    return cached;
}

std::string excerpt(const std::string& text, size_t max)
{
    std::string one;
    for (char c : text)
        one += c == '\n' ? ' ' : c;
    while (one.find("  ") != std::string::npos)
        one.erase(one.find("  "), 1);
    if (one.size() > max)
    {
        one.resize(max);
        one += "...";
    }
    return one;
}
} // namespace

std::string searchDocs(const std::string& query, int count)
{
    LILA_ZONE();

    const std::vector<Chunk>& chunks = index();
    std::vector<std::string> terms = words(query);
    if (terms.empty() || chunks.empty())
        return "Give a query, e.g. \"bevel the top rim\".";
    std::map<std::string, size_t> df;
    double avgLength = 0.0;
    for (const Chunk& c : chunks)
    {
        avgLength += double(c.length);
        for (const std::string& t : terms)
            df[t] += c.terms.contains(t);
    }
    avgLength /= double(chunks.size());
    // BM25.
    constexpr double k1 = 1.2, b = 0.75;
    std::vector<std::pair<double, size_t>> scored;
    for (size_t i = 0; i < chunks.size(); ++i)
    {
        double score = 0.0;
        for (const std::string& t : terms)
        {
            auto it = chunks[i].terms.find(t);
            if (it == chunks[i].terms.end())
                continue;
            const double idf = std::log(1.0 + (double(chunks.size()) - double(df[t]) + 0.5) / (double(df[t]) + 0.5));
            const double tf = double(it->second);
            score += idf * tf * (k1 + 1.0) / (tf + k1 * (1.0 - b + b * double(chunks[i].length) / avgLength));
        }
        if (score > 0.0)
            scored.emplace_back(score, i);
    }
    std::sort(scored.begin(), scored.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    if (scored.empty())
        return "Nothing matches. Try other words, or list_commands with part of a command name.";
    std::string out;
    for (size_t i = 0; i < scored.size() && int(i) < std::clamp(count, 1, 20); ++i)
    {
        const Chunk& c = chunks[scored[i].second];
        out += "- " + c.ref + ": " + excerpt(c.text, c.ref.starts_with("command") ? 220 : 320) + "\n";
    }
    out += "(list_commands(filter=name) gives a command's flags, and read_guide(topic) the whole guide.)\n";
    return out;
}

void registerDocSearch()
{
    Server::get().addTool({
        .name = "search_docs",
        .description = "Search Lila's command docs, agent guides and examples by what you want to do, e.g. \"bevel the top rim\" or "
                       "\"scatter rocks on terrain\". Returns the best matches, each with where it comes from and a short excerpt.",
        .inputSchema = {{"type", "object"},
                        {"properties",
                         {{"query", {{"type", "string"}}},
                          {"count", {{"type", "integer"}, {"description", "Matches to return (default 6)."}}}}},
                        {"required", {"query"}}},
        .run = [](const json& args) { return searchDocs(args.value("query", ""), args.value("count", 6)); },
    });
}
} // namespace lila::mcp
