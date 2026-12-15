#include "mayacompat/mel/Pattern.h"
#include "mayacompat/mel/Runtime.h"

#include "core/Paths.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>

namespace lila::mayacompat::mel
{
namespace fileimpl
{
namespace fs = std::filesystem;

std::map<int, std::FILE*>& handles()
{
    static std::map<int, std::FILE*> h;
    return h;
}

std::FILE* handle(Args& a, size_t i = 0)
{
    auto it = handles().find(a.integer(i));
    if (it == handles().end())
        throw CommandError(std::format("{}: the file is not open.", a.name));
    return it->second;
}

/** The file id, or 0 when it cannot be opened. */
Value open(Args& a)
{
    a.count(1, 2);
    const fs::path path = paths::fromUtf8(a.str(0));
    const std::string mode = a.size() > 1 ? a.str(1) : "w";
#ifdef _WIN32
    std::FILE* f = _wfopen(path.c_str(), std::wstring(mode.begin(), mode.end()).c_str());
#else
    std::FILE* f = std::fopen(path.c_str(), mode.c_str());
#endif
    if (!f)
        return 0;
    const int id = handles().empty() ? 1 : handles().rbegin()->first + 1;
    handles()[id] = f;
    return id;
}

Value close(Args& a)
{
    a.count(1, 1);
    const int result = std::fclose(handle(a));
    handles().erase(a.integer(0));
    return result == 0;
}

Value print(Args& a)
{
    a.count(2, 2);
    const std::string s = a.items[1].kind == Argument::Plain ? printed(a.value(1)) : a.str(1);
    std::fwrite(s.data(), 1, s.size(), handle(a));
    return {};
}

double readNumber(std::FILE* f)
{
    double d = 0;
    return std::fread(&d, sizeof d, 1, f) == 1 ? d : 0.0;
}

/** fread(id, variable): binary data of the variable's type; a string runs to a null or the end. */
Value read(Args& a)
{
    a.count(2, 2);
    std::FILE* f = handle(a);
    switch (a.value(1).type())
    {
    case Type::Int:
    {
        int32_t i = 0;
        return std::fread(&i, sizeof i, 1, f) == 1 ? i : 0;
    }
    case Type::Float: return readNumber(f);
    case Type::Vector:
    {
        Vec v;
        for (int i = 0; i < 3; ++i)
            v[i] = readNumber(f);
        return v;
    }
    case Type::String: break;
    default: throw CommandError("fread: the variable must be an int, float, string or vector.");
    }
    std::string s;
    for (int c = std::fgetc(f); c != EOF && c != 0; c = std::fgetc(f))
        s += char(c);
    return s;
}

/** fwrite(id, value): what fread reads back. */
Value writeBinary(Args& a)
{
    a.count(2, 2);
    std::FILE* f = handle(a);
    const Value v = a.value(1);
    if (v.type() == Type::Int)
        std::fwrite(&v.as<int32_t>(), sizeof(int32_t), 1, f);
    else if (v.type() == Type::Float)
        std::fwrite(&v.as<double>(), sizeof(double), 1, f);
    else if (v.type() == Type::Vector)
        std::fwrite(&v.as<Vec>(), sizeof(Vec), 1, f);
    else
    {
        const std::string s = toString(v);
        std::fwrite(s.c_str(), 1, s.size() + 1, f);
    }
    return {};
}

/** The next line, its newline included. */
Value getLine(Args& a)
{
    a.count(1, 1);
    std::FILE* f = handle(a);
    std::string s;
    for (int c = std::fgetc(f); c != EOF; c = std::fgetc(f))
    {
        if (c == '\r')
            continue;
        s += char(c);
        if (c == '\n')
            break;
    }
    return s;
}

Value getWord(Args& a)
{
    a.count(1, 2);
    std::FILE* f = handle(a);
    const std::string separators = a.size() > 1 ? a.str(1) : " \t\r\n";
    const auto separates = [&](int c) { return separators.find(char(c)) != std::string::npos; };
    int c = std::fgetc(f);
    while (c != EOF && separates(c))
        c = std::fgetc(f);
    std::string s;
    for (; c != EOF && !separates(c); c = std::fgetc(f))
        s += char(c);
    return s;
}

/** True at the end of the file, before a read has hit it. */
Value atEnd(Args& a)
{
    a.count(1, 1);
    std::FILE* f = handle(a);
    const int c = std::fgetc(f);
    if (c == EOF)
        return 1;
    std::ungetc(c, f);
    return 0;
}

Value rewind(Args& a)
{
    a.count(1, 1);
    std::rewind(handle(a));
    return {};
}

Value flush(Args& a)
{
    a.count(1, 1);
    std::fflush(handle(a));
    return {};
}

Value fileTest(Args& a)
{
    static constexpr const char* flags[] = {"r", "w", "x", "f", "d", "l", "s", "e"};
    std::string test;
    for (const char* name : flags)
        if (a.flag(name))
            test = name;
    a.count(1, 1);
    if (test.empty())
        throw CommandError("filetest: no test given.");
    const fs::path path = paths::fromUtf8(a.str(0));
    std::error_code ec;
    if (!fs::exists(path, ec))
        return 0;
    const bool directory = fs::is_directory(path, ec);
    switch (test[0])
    {
    case 'f': return Value(fs::is_regular_file(path, ec));
    case 'd': return Value(directory);
    case 'l': return Value(fs::is_symlink(path, ec));
    case 's': return Value(!directory && fs::file_size(path, ec) > 0);
    case 'w': return Value((fs::status(path, ec).permissions() & fs::perms::owner_write) != fs::perms::none);
    case 'x': return Value((fs::status(path, ec).permissions() & fs::perms::owner_exec) != fs::perms::none);
    default: return 1;
    }
}

Value sysFile(Args& a)
{
    std::error_code ec;
    const auto path = [&](size_t i) { return paths::fromUtf8(a.str(i)); };
    if (const auto to = a.option("rename", "ren"))
        fs::rename(path(0), paths::fromUtf8(*to), ec);
    else if (const auto moved = a.option("move", "mov"))
    {
        const fs::path target = paths::fromUtf8(*moved);
        fs::rename(path(0), target, ec);
    }
    else if (const auto copy = a.option("copy", "cp"))
        fs::copy_file(path(0), paths::fromUtf8(*copy), fs::copy_options::overwrite_existing, ec);
    else if (a.flag("delete", "del"))
        return Value(fs::is_regular_file(path(0), ec) && fs::remove(path(0), ec));
    else if (a.flag("makeDir", "md"))
    {
        fs::create_directories(path(0), ec);
        return Value(fs::is_directory(path(0), ec));
    }
    else if (a.flag("removeEmptyDir", "red"))
        return Value(fs::is_directory(path(0), ec) && fs::remove(path(0), ec));
    else
    {
        a.noFlags();
        throw CommandError("sysFile: no operation given.");
    }
    return Value(!ec);
}

Value fileList(Args& a)
{
    const auto folder = a.option("folder", "fld");
    const auto spec = a.option("filespec", "fs");
    a.count(0, 0);
    std::vector<std::string> out;
    std::error_code ec;
    const fs::path dir = folder ? paths::fromUtf8(*folder) : fs::current_path(ec);
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    {
        std::string name = paths::toUtf8(it->path().filename());
        if (!spec || globMatch(*spec, name))
            out.push_back(std::move(name));
    }
    std::sort(out.begin(), out.end());
    return out;
}

size_t lastSlash(const std::string& s)
{
    return s.find_last_of("/\\");
}

std::string fileName(std::string s)
{
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\'))
        s.pop_back();
    const size_t slash = lastSlash(s);
    return slash == std::string::npos || s.size() == 1 ? s : s.substr(slash + 1);
}

Value directoryName(Args& a)
{
    a.count(1, 1);
    const std::string s = a.str(0);
    const size_t slash = lastSlash(s);
    if (slash == std::string::npos)
        return ".";
    return slash == 0 ? s.substr(0, 1) : s.substr(0, slash);
}

/** basename(path[, suffix]) */
Value baseName(Args& a)
{
    a.count(1, 2);
    std::string s = fileName(a.str(0));
    const std::string suffix = a.size() > 1 ? a.str(1) : "";
    if (!suffix.empty() && s.ends_with(suffix) && s.size() > suffix.size())
        s.resize(s.size() - suffix.size());
    return s;
}

Value baseNameWithoutExtension(Args& a)
{
    a.count(1, 1);
    const std::string s = fileName(a.str(0));
    return s.substr(0, s.rfind('.'));
}

Value extension(Args& a)
{
    a.count(1, 1);
    const std::string s = fileName(a.str(0));
    const size_t dot = s.rfind('.');
    return dot == std::string::npos ? std::string() : s.substr(dot + 1);
}

Value workingDirectory(Args& a)
{
    a.count(0, 0);
    std::error_code ec;
    return paths::toUtf8(fs::current_path(ec));
}

Value changeDirectory(Args& a)
{
    a.count(1, 1);
    std::error_code ec;
    fs::current_path(paths::fromUtf8(a.str(0)), ec);
    return ec ? -1 : 0;
}

Value toNative(Args& a)
{
    a.count(1, 1);
    std::string s = a.str(0);
#ifdef _WIN32
    std::replace(s.begin(), s.end(), '/', '\\');
#endif
    return s;
}

Value fromNative(Args& a)
{
    a.count(1, 1);
    std::string s = a.str(0);
#ifdef _WIN32
    std::replace(s.begin(), s.end(), '\\', '/');
#endif
    return s;
}

Value getEnvironment(Args& a)
{
    a.count(1, 1);
    const char* v = std::getenv(a.str(0).c_str());
    return std::string(v ? v : "");
}

Value putEnvironment(Args& a)
{
    a.count(2, 2);
#ifdef _WIN32
    return _putenv_s(a.str(0).c_str(), a.str(1).c_str()) == 0 ? 0 : -1;
#else
    return setenv(a.str(0).c_str(), a.str(1).c_str(), 1) == 0 ? 0 : -1;
#endif
}
} // namespace fileimpl

void addFileBuiltins(std::unordered_map<std::string, BuiltinDef>& table)
{
    using namespace fileimpl;
    static constexpr BuiltinDef defs[] = {
        {"fopen", open},
        {"fclose", close},
        {"fprint", print},
        {"fread", read},
        {"fwrite", writeBinary},
        {"fgetline", getLine},
        {"fgetword", getWord},
        {"feof", atEnd},
        {"frewind", rewind},
        {"fflush", flush},
        {"filetest", fileTest},
        {"sysFile", sysFile},
        {"getFileList", fileList},
        {"dirname", directoryName},
        {"basename", baseName},
        {"basenameEx", baseNameWithoutExtension},
        {"fileBaseName", baseNameWithoutExtension},
        {"fileExtension", extension},
        {"pwd", workingDirectory},
        {"chdir", changeDirectory},
        {"toNativePath", toNative},
        {"fromNativePath", fromNative},
        {"getenv", getEnvironment},
        {"putenv", putEnvironment},
    };
    for (const BuiltinDef& d : defs)
        table.emplace(d.name, d);
}
} // namespace lila::mayacompat::mel
