#include "learn/Tokens.h"

namespace lila::learn::tokens
{
namespace
{
Resolver& resolver()
{
    static Resolver r;
    return r;
}

bool knownKind(std::string_view k)
{
    return k == "action" || k == "attr" || k == "panel" || k == "command";
}
} // namespace

std::vector<Token> parse(std::string_view text)
{
    std::vector<Token> out;
    size_t pos = 0;
    while ((pos = text.find('{', pos)) != std::string_view::npos)
    {
        const size_t close = text.find('}', pos);
        if (close == std::string_view::npos)
            break;
        std::string_view inner = text.substr(pos + 1, close - pos - 1);
        const size_t colon = inner.find(':');
        if (colon != std::string_view::npos && knownKind(inner.substr(0, colon)) && colon + 1 < inner.size() &&
            inner.find_first_of(" {\n") == std::string_view::npos)
        {
            out.push_back({std::string(inner.substr(0, colon)), std::string(inner.substr(colon + 1)), pos, close + 1});
            pos = close + 1;
        }
        else
            ++pos;
    }
    return out;
}

void setResolver(Resolver fn)
{
    resolver() = std::move(fn);
}

std::string render(std::string_view text, const Resolver& fn)
{
    std::string out;
    size_t at = 0;
    for (const Token& t : parse(text))
    {
        out += text.substr(at, t.begin - at);
        out += fn ? fn(t) : t.arg;
        at = t.end;
    }
    out += text.substr(at);
    return out;
}

std::string render(std::string_view text)
{
    return render(text, resolver());
}
} // namespace lila::learn::tokens
