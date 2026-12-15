#include "tex/SlangRt.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "tex/Plan.h"

#include <slang-com-ptr.h>
#include <slang.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <cstdlib>
#include <thread>
#include <vector>


namespace lila::tex::slangrt
{
namespace
{
struct State
{
    std::mutex mutex;
    Slang::ComPtr<slang::IGlobalSession> global;
    bool tried = false;
    std::string globalError;
    std::map<uint64_t, std::shared_ptr<const CpuKernel>> kernels;
    CacheStats stats;
    std::atomic<int> moduleCounter = 0;
    /** Slang's build tag, which keys the disk cache; set once by knownBuildTag. */
    std::string buildTag;
    std::once_flag tagOnce;
};

State& state()
{
    static State s;
    return s;
}

/**
 * Slang allocates through its own mimalloc, which keeps memory freed after a compile for reuse: GBs once a texture set
 * has compiled many passes, kept until Lila quits. Purging freed pages straight away returns it, at no measurable cost
 * to compile time. mimalloc reads the option when slang-compiler.dll loads, which is delay-loaded for this, so it is set
 * before the first global session. A value set in the environment wins.
 */
void tuneSlangAllocator()
{
    static std::once_flag once;
    std::call_once(once, [] {
        if (!std::getenv("MIMALLOC_PURGE_DELAY"))
#ifdef _WIN32
            _putenv_s("MIMALLOC_PURGE_DELAY", "0");
#else
            setenv("MIMALLOC_PURGE_DELAY", "0", 0);
#endif
    });
}

std::string text(slang::IBlob* blob) { return blob ? std::string(static_cast<const char*>(blob->getBufferPointer()), blob->getBufferSize()) : std::string(); }

/** Under the state mutex. */
slang::IGlobalSession* global(std::string* err)
{
    State& s = state();
    if (!s.tried)
    {
        s.tried = true;
        tuneSlangAllocator();
        if (SLANG_FAILED(slang::createGlobalSession(s.global.writeRef())))
            s.globalError = "Slang couldn't start";
    }
    if (!s.global && err)
        *err = s.globalError;
    return s.global.get();
}

/** Loads source as a module, links it with texMain. */
Slang::ComPtr<slang::IComponentType> link(slang::ISession* session, const std::string& source, std::string* err)
{
    State& s = state();
    Slang::ComPtr<slang::IBlob> diag;
    const std::string name = "texpass" + std::to_string(++s.moduleCounter);
    slang::IModule* module = session->loadModuleFromSourceString(name.c_str(), (name + ".slang").c_str(), source.c_str(), diag.writeRef());
    if (!module)
    {
        *err = text(diag);
        return {};
    }
    Slang::ComPtr<slang::IEntryPoint> entry;
    if (SLANG_FAILED(module->findEntryPointByName("texMain", entry.writeRef())))
    {
        *err = "no texMain entry point";
        return {};
    }
    slang::IComponentType* parts[] = {module, entry.get()};
    Slang::ComPtr<slang::IComponentType> program;
    if (SLANG_FAILED(session->createCompositeComponentType(parts, 2, program.writeRef(), diag.writeRef())))
    {
        *err = text(diag);
        return {};
    }
    Slang::ComPtr<slang::IComponentType> linked;
    if (SLANG_FAILED(program->link(linked.writeRef(), diag.writeRef())))
    {
        *err = text(diag);
        return {};
    }
    return linked;
}

/**
 * Slang global sessions aren't thread-safe, so SPIR-V compiles each take one from this pool, which grows to a few per core
 * group: a set's passes compile side by side instead of one after another.
 */
class SessionPool
{
public:
    Slang::ComPtr<slang::IGlobalSession> acquire()
    {
        {
            std::unique_lock lock(mMutex);
            mFreed.wait(lock, [&] { return !mFree.empty() || mCount < limit(); });
            if (!mFree.empty())
            {
                Slang::ComPtr<slang::IGlobalSession> g = mFree.back();
                mFree.pop_back();
                return g;
            }
            ++mCount;
        }
        Slang::ComPtr<slang::IGlobalSession> g;
        tuneSlangAllocator();
        if (SLANG_FAILED(slang::createGlobalSession(g.writeRef())))
        {
            std::scoped_lock lock(mMutex);
            --mCount;
            mFreed.notify_one();
            return {};
        }
        return g;
    }

    void releaseIdle()
    {
        std::vector<Slang::ComPtr<slang::IGlobalSession>> idle;
        {
            std::scoped_lock lock(mMutex);
            idle.swap(mFree);
            mCount -= int(idle.size());
        }
        mFreed.notify_all();
    }

    void release(Slang::ComPtr<slang::IGlobalSession>& g)
    {
        if (!g)
            return;
        std::scoped_lock lock(mMutex);
        mFree.push_back(g);
        mFreed.notify_one();
    }

private:
    static int limit() { return int(std::clamp(std::thread::hardware_concurrency() / 4u, 2u, 8u)); }

    std::mutex mMutex;
    std::condition_variable mFreed;
    std::vector<Slang::ComPtr<slang::IGlobalSession>> mFree;
    int mCount = 0;
};

SessionPool& sessionPool()
{
    static SessionPool* pool = new SessionPool();
    return *pool;
}

/** Compiled SPIR-V kept across sessions, by source and Slang build: <config>/cache/texspirv/<hash>.spv. */
std::filesystem::path diskCacheFile(const std::string& source, const char* buildTag)
{
    const uint64_t h = hash64(source, hash64(std::string("spirv_1_6 column v1 ") + (buildTag ? buildTag : "")));
    return paths::userConfigDir() / "cache" / "texspirv" / std::format("{:016x}.spv", h);
}

std::vector<uint32_t> readCached(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return {};
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= 0 || size % 4)
        return {};
    std::vector<uint32_t> code(size_t(size) / 4);
    in.seekg(0);
    in.read(reinterpret_cast<char*>(code.data()), size);
    // SPIR-V starts with its magic number; anything else is a torn write.
    if (!in || code[0] != 0x07230203u)
        return {};
    return code;
}

void writeCached(const std::filesystem::path& file, const std::vector<uint32_t>& code)
{
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::filesystem::path tmp = file;
    tmp += std::format(".{}.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id()));
    {
        std::ofstream out(tmp, std::ios::binary);
        if (!out)
            return;
        out.write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size() * 4));
        if (!out)
            return;
    }
    std::filesystem::rename(tmp, file, ec);
    if (ec)
        std::filesystem::remove(tmp, ec);
}

std::shared_ptr<const CpuKernel> compileCpu(const std::string& source, std::string* err)
{
    LILA_ZONE();
    slang::IGlobalSession* g = global(err);
    if (!g)
        return nullptr;
    slang::TargetDesc target{};
    target.format = SLANG_SHADER_HOST_CALLABLE;
    target.profile = g->findProfile("sm_5_0");
    slang::SessionDesc desc{};
    desc.targets = &target;
    desc.targetCount = 1;
    Slang::ComPtr<slang::ISession> session;
    if (SLANG_FAILED(g->createSession(desc, session.writeRef())))
    {
        *err = "couldn't create a Slang session";
        return nullptr;
    }
    Slang::ComPtr<slang::IComponentType> linked = link(session.get(), source, err);
    if (!linked)
        return nullptr;
    Slang::ComPtr<slang::IBlob> diag;
    Slang::ComPtr<ISlangSharedLibrary> lib;
    if (SLANG_FAILED(linked->getEntryPointHostCallable(0, 0, lib.writeRef(), diag.writeRef())) || !lib)
    {
        *err = "CPU compile failed: " + text(diag);
        return nullptr;
    }
    auto kernel = std::make_shared<CpuKernel>();
    kernel->fn = reinterpret_cast<CpuKernel::Fn>(lib->findFuncByName("texMain"));
    if (!kernel->fn)
    {
        *err = "compiled pass has no texMain";
        return nullptr;
    }
    slang::ProgramLayout* layout = linked->getLayout();
    bool found[4] = {false, false, false, false};
    for (unsigned i = 0; i < layout->getParameterCount(); ++i)
    {
        slang::VariableLayoutReflection* p = layout->getParameterByIndex(i);
        const std::string name = p->getName() ? p->getName() : "";
        const size_t off = p->getOffset(SLANG_PARAMETER_CATEGORY_UNIFORM);
        const size_t size = p->getTypeLayout()->getSize(SLANG_PARAMETER_CATEGORY_UNIFORM);
        kernel->globalsSize = std::max(kernel->globalsSize, off + size);
        if (name == "gPass")
            kernel->offPass = off, found[0] = true;
        else if (name == "gU")
            kernel->offU = off, found[1] = true;
        else if (name == "gArena")
            kernel->offArena = off, found[2] = true;
        else if (name == "gOut")
            kernel->offOut = off, found[3] = true;
    }
    if (!found[0] || !found[1] || !found[3])
    {
        *err = "compiled pass is missing a binding";
        return nullptr;
    }
    // A pass that reads no buffer may have had gArena optimised out; it's then never touched.
    if (!found[2])
        kernel->offArena = SIZE_MAX;
    kernel->keepAlive = std::shared_ptr<void>(lib.detach(), [](void* p) { static_cast<ISlangSharedLibrary*>(p)->release(); });
    return kernel;
}
} // namespace

bool cpuAvailable(std::string* why)
{
    std::string err;
    auto k = cpuKernel("[shader(\"compute\")][numthreads(1, 1, 1)] void texMain(uint3 id : SV_DispatchThreadID) {}\n"
                       "struct TexPassHeader { float4 res; float4 uv; };\nConstantBuffer<TexPassHeader> gPass;\nStructuredBuffer<float4> gU;\n"
                       "StructuredBuffer<float4> gArena;\nRWStructuredBuffer<float4> gOut;\n",
                       0x7e5a11ab1eull, &err);
    if (!k && why)
        *why = err;
    return k != nullptr;
}

std::shared_ptr<const CpuKernel> cpuKernel(const std::string& source, uint64_t hash, std::string* err)
{
    State& s = state();
    std::lock_guard lock(s.mutex);
    if (auto it = s.kernels.find(hash); it != s.kernels.end())
    {
        ++s.stats.hits;
        return it->second;
    }
    std::string why;
    auto k = compileCpu(source, &why);
    if (!k)
    {
        ++s.stats.failures;
        if (err)
            *err = why;
        return nullptr;
    }
    ++s.stats.compiles;
    s.kernels[hash] = k;
    return k;
}

/** The Slang build tag that keys the disk cache, read from one global session the first time. */
const std::string& knownBuildTag()
{
    State& s = state();
    std::call_once(s.tagOnce, [&] {
        Slang::ComPtr<slang::IGlobalSession> g = sessionPool().acquire();
        if (g && g->getBuildTagString())
            s.buildTag = g->getBuildTagString();
        sessionPool().release(g);
    });
    return s.buildTag;
}

std::vector<uint32_t> spirv(const std::string& source, std::string* err)
{
    LILA_ZONE();
    // A cache hit needs no global session: each one loads Slang's core module, and passes compile side by side.
    const std::filesystem::path cached = diskCacheFile(source, knownBuildTag().c_str());
    if (std::vector<uint32_t> code = readCached(cached); !code.empty())
        return code;
    SessionPool& pool = sessionPool();
    Slang::ComPtr<slang::IGlobalSession> g = pool.acquire();
    if (!g)
    {
        if (err)
            *err = "Slang couldn't start";
        return {};
    }
    struct Release
    {
        SessionPool& pool;
        Slang::ComPtr<slang::IGlobalSession>& g;
        ~Release() { pool.release(g); }
    } release{pool, g};


    slang::CompilerOptionEntry options[2];
    options[0].name = slang::CompilerOptionName::VulkanUseEntryPointName;
    options[0].value.intValue0 = 1;
    options[1].name = slang::CompilerOptionName::MatrixLayoutColumn;
    options[1].value.intValue0 = 1;
    slang::TargetDesc target{};
    target.format = SLANG_SPIRV;
    target.profile = g->findProfile("spirv_1_6");
    target.compilerOptionEntries = options;
    target.compilerOptionEntryCount = 2;
    slang::SessionDesc desc{};
    desc.targets = &target;
    desc.targetCount = 1;
    Slang::ComPtr<slang::ISession> session;
    if (SLANG_FAILED(g->createSession(desc, session.writeRef())))
    {
        if (err)
            *err = "couldn't create a Slang session";
        return {};
    }
    std::string why;
    Slang::ComPtr<slang::IComponentType> linked = link(session.get(), source, &why);
    if (!linked)
    {
        if (err)
            *err = why;
        return {};
    }
    Slang::ComPtr<slang::IBlob> code, diag;
    if (SLANG_FAILED(linked->getEntryPointCode(0, 0, code.writeRef(), diag.writeRef())) || !code)
    {
        if (err)
            *err = text(diag);
        return {};
    }
    std::vector<uint32_t> out(code->getBufferSize() / 4);
    std::memcpy(out.data(), code->getBufferPointer(), out.size() * 4);
    writeCached(cached, out);
    return out;
}

CacheStats cacheStats()
{
    std::lock_guard lock(state().mutex);
    return state().stats;
}

void releaseIdleSessions() { sessionPool().releaseIdle(); }

void clearCache()
{
    std::lock_guard lock(state().mutex);
    state().kernels.clear();
    state().stats = {};
}
} // namespace lila::tex::slangrt
