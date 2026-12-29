#include "io/UndoRecord.h"

#include "core/Events.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "core/Progress.h"
#include "core/Workspace.h"
#include "geo/Mesh.h"
#include "io/References.h"
#include "io/SceneFile.h"
#include "io/SceneHistory.h"
#include "ops/Command.h"
#include "ops/Undo.h"
#include "scene/Anim.h"
#include "scene/Graph.h"
#include "scene/MeshData.h"
#include "scene/MeshPaging.h"
#include "scene/ObjectDisplay.h"
#include "scene/Picker.h"
#include "scene/Poses.h"
#include "scene/RenderSettings.h"
#include "scene/SceneData.h"
#include "scene/SceneScripts.h"

#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace lila::io::undoRecord
{
namespace fs = std::filesystem;
using json = nlohmann::json;
using scene::Graph;
using scene::NodeId;

namespace
{
constexpr const char* kSection = "undoHistory";
constexpr size_t kBlock = 64 * 1024;
constexpr size_t kInline = 2048;
constexpr uint32_t kRecordMagic = 0x5248494C; // "LIHR"
constexpr char kFileMagic[8] = {'L', 'I', 'L', 'A', 'H', 'I', 'S', '1'};

enum RecordType : uint8_t
{
    kBlockRecord = 1,
    kDocRecord = 2,
    kManifestRecord = 3,
};

struct Key
{
    uint64_t a = 0, b = 0;
    bool operator==(const Key&) const = default;
    explicit operator bool() const { return (a | b) != 0; }
    json toJson() const { return json::array({a, b}); }
    static Key fromJson(const json& j)
    {
        if (!j.is_array() || j.size() != 2)
            return {};
        return {j[0].get<uint64_t>(), j[1].get<uint64_t>()};
    }
};

struct KeyHash
{
    size_t operator()(const Key& k) const { return size_t(k.a ^ (k.b * 0x9E3779B97F4A7C15ull)); }
};

uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

uint64_t avalanche(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

/** Two independent 64-bit lanes over the bytes: content addresses for blocks and documents. */
Key hashBytes(const void* data, size_t n, uint8_t type)
{
    const auto* s = static_cast<const uint8_t*>(data);
    uint64_t a = 0x243F6A8885A308D3ull ^ (uint64_t(type) << 56) ^ n;
    uint64_t b = 0x13198A2E03707344ull + n * 0x9E3779B97F4A7C15ull;
    size_t i = 0;
    for (; i + 16 <= n; i += 16)
    {
        uint64_t x, y;
        std::memcpy(&x, s + i, 8);
        std::memcpy(&y, s + i + 8, 8);
        a = rotl(a ^ (x * 0x87C37B91114253D5ull), 31) * 0x4CF5AD432745937Full;
        b = rotl(b ^ (y * 0x4CF5AD432745937Full), 33) * 0x87C37B91114253D5ull;
    }
    uint64_t tail[2] = {0, 0};
    std::memcpy(tail, s + i, n - i);
    a ^= tail[0] * 0x9E3779B97F4A7C15ull;
    b ^= tail[1] * 0xC2B2AE3D27D4EB4Full;
    a = avalanche(a + rotl(b, 17));
    b = avalanche(b ^ a ^ 0xA0761D6478BD642Full);
    if (!a && !b)
        a = 1;
    return {a, b};
}

/** Packed arrays keep their element type in the binary subtype, which from_cbor only reads back when told to. */
json parseCbor(const std::string& bytes)
{
    return json::from_cbor(bytes, true, true, json::cbor_tag_handler_t::store);
}

#pragma pack(push, 1)
struct RecordHeader
{
    uint32_t magic = kRecordMagic;
    uint8_t type = 0;
    uint8_t pad[3] = {0, 0, 0};
    uint32_t raw = 0;
    uint32_t stored = 0;
    uint64_t a = 0, b = 0;
};
#pragma pack(pop)

/**
 * The history file: an append-only log of zstd records (blocks, documents, manifests) keyed by content. A torn tail
 * from a crash is cut off on open; the last manifest wins.
 */
class Store
{
public:
    bool open(const fs::path& p, std::string* err)
    {
        std::scoped_lock lock(mMutex);
        mIndex.clear();
        mManifest = json();
        mPath = p;
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        mCreated = !fs::exists(p, ec);
        if (mCreated)
        {
            std::ofstream create(p, std::ios::binary);
            create.write(kFileMagic, sizeof(kFileMagic));
            if (!create)
                return fail(err, "can't create " + p.string());
        }
        mFile.open(p, std::ios::in | std::ios::out | std::ios::binary);
        if (!mFile)
            return fail(err, "can't open " + p.string());
        char magic[8] = {};
        mFile.read(magic, 8);
        if (!mFile || std::memcmp(magic, kFileMagic, 8) != 0)
            return fail(err, p.string() + " is not an undo history file");
        const uint64_t size = fs::file_size(p, ec);
        uint64_t at = 8;
        while (at + sizeof(RecordHeader) <= size)
        {
            RecordHeader h;
            mFile.seekg(std::streamoff(at));
            mFile.read(reinterpret_cast<char*>(&h), sizeof(h));
            if (!mFile || h.magic != kRecordMagic || at + sizeof(h) + h.stored > size)
                break;
            const uint64_t body = at + sizeof(h);
            if (h.type == kManifestRecord)
                mManifestAt = {body, h.stored, h.raw};
            else
                mIndex[{h.a, h.b}] = {body, h.stored, h.raw};
            at = body + h.stored;
        }
        mFile.clear();
        mEnd = at;
        if (at < size)
        {
            mFile.close();
            fs::resize_file(p, at, ec);
            mFile.open(p, std::ios::in | std::ios::out | std::ios::binary);
        }
        if (mManifestAt.stored)
            if (auto raw = readAt(mManifestAt))
                try
                {
                    mManifest = parseCbor(*raw);
                }
                catch (const std::exception& e)
                {
                    log::warn("undo history: manifest in {} unreadable: {}", p.string(), e.what());
                }
        return true;
    }

    void close()
    {
        std::scoped_lock lock(mMutex);
        if (mFile.is_open())
            mFile.close();
        mIndex.clear();
        mPath.clear();
        mManifestAt = {};
        mManifest = json();
    }

    bool isOpen() const { return !mPath.empty(); }
    const fs::path& path() const { return mPath; }
    /** Made by this open() and never saved to since: it holds nothing a later session could use. */
    bool unsaved() const { return mCreated && mManifest.is_null(); }

    bool has(const Key& k)
    {
        std::scoped_lock lock(mMutex);
        return mIndex.contains(k);
    }

    void put(RecordType type, const Key& k, std::string_view raw)
    {
        std::string packed(ZSTD_compressBound(raw.size()), '\0');
        const size_t n = ZSTD_compress(packed.data(), packed.size(), raw.data(), raw.size(), 3);
        if (ZSTD_isError(n))
            throw std::runtime_error(std::string("compress: ") + ZSTD_getErrorName(n));
        packed.resize(n);
        std::scoped_lock lock(mMutex);
        if (!mFile.is_open() || (type != kManifestRecord && mIndex.contains(k)))
            return;
        RecordHeader h;
        h.type = type;
        h.raw = uint32_t(raw.size());
        h.stored = uint32_t(packed.size());
        h.a = k.a;
        h.b = k.b;
        mFile.clear();
        mFile.seekp(std::streamoff(mEnd));
        mFile.write(reinterpret_cast<const char*>(&h), sizeof(h));
        mFile.write(packed.data(), std::streamsize(packed.size()));
        mFile.flush();
        if (!mFile)
            throw std::runtime_error("can't write " + mPath.string());
        const Loc loc{mEnd + sizeof(h), h.stored, h.raw};
        mEnd += sizeof(h) + packed.size();
        if (type == kManifestRecord)
            mManifestAt = loc;
        else
            mIndex[k] = loc;
    }

    std::optional<std::string> get(const Key& k)
    {
        std::scoped_lock lock(mMutex);
        auto it = mIndex.find(k);
        if (it == mIndex.end())
            return std::nullopt;
        return readAt(it->second);
    }

    void putManifest(const json& m)
    {
        const std::vector<uint8_t> bytes = json::to_cbor(m);
        put(kManifestRecord, {}, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        std::scoped_lock lock(mMutex);
        mManifest = m;
    }

    json manifest()
    {
        std::scoped_lock lock(mMutex);
        return mManifest;
    }

    uint64_t bytes()
    {
        std::scoped_lock lock(mMutex);
        return mEnd;
    }

private:
    struct Loc
    {
        uint64_t at = 0;
        uint32_t stored = 0;
        uint32_t raw = 0;
    };

    static bool fail(std::string* err, std::string msg)
    {
        if (err)
            *err = std::move(msg);
        return false;
    }

    std::optional<std::string> readAt(const Loc& loc)
    {
        std::string packed(loc.stored, '\0');
        mFile.clear();
        mFile.seekg(std::streamoff(loc.at));
        mFile.read(packed.data(), std::streamsize(packed.size()));
        if (!mFile)
            return std::nullopt;
        std::string raw(loc.raw, '\0');
        const size_t n = ZSTD_decompress(raw.data(), raw.size(), packed.data(), packed.size());
        if (ZSTD_isError(n) || n != raw.size())
            return std::nullopt;
        return raw;
    }

    std::mutex mMutex;
    std::fstream mFile;
    fs::path mPath;
    bool mCreated = false;
    std::unordered_map<Key, Loc, KeyHash> mIndex;
    Loc mManifestAt;
    json mManifest;
    uint64_t mEnd = 0;
};

/** Binary values of a document at least kInline long become lists of block keys, stored once each. */
void packBlobs(json& j, Store& store)
{
    if (j.is_binary())
    {
        const auto& bin = j.get_binary();
        if (bin.size() < kInline)
            return;
        json keys = json::array();
        for (size_t at = 0; at < bin.size(); at += kBlock)
        {
            const size_t n = std::min(kBlock, bin.size() - at);
            const Key k = hashBytes(bin.data() + at, n, kBlockRecord);
            if (!store.has(k))
                store.put(kBlockRecord, k, std::string_view(reinterpret_cast<const char*>(bin.data() + at), n));
            keys.push_back(k.toJson());
        }
        j = json{{"$blob", std::move(keys)}, {"n", bin.size()}, {"st", bin.has_subtype() ? int64_t(bin.subtype()) : int64_t(-1)}};
        return;
    }
    if (j.is_object() || j.is_array())
        for (auto& child : j)
            packBlobs(child, store);
}

void unpackBlobs(json& j, Store& store)
{
    if (j.is_object())
    {
        if (auto it = j.find("$blob"); it != j.end() && it->is_array())
        {
            json::binary_t::container_type bytes;
            bytes.reserve(j.value("n", size_t(0)));
            for (const json& kj : *it)
            {
                std::optional<std::string> block = store.get(Key::fromJson(kj));
                if (!block)
                    throw std::runtime_error("a block of the recorded state is missing");
                bytes.insert(bytes.end(), block->begin(), block->end());
            }
            const int64_t st = j.value("st", int64_t(-1));
            j = st >= 0 ? json::binary(std::move(bytes), uint64_t(st)) : json::binary(std::move(bytes));
            return;
        }
        for (auto& [k, v] : j.items())
            unpackBlobs(v, store);
    }
    else if (j.is_array())
        for (auto& child : j)
            unpackBlobs(child, store);
}

Key putDoc(json doc, Store& store)
{
    packBlobs(doc, store);
    const std::vector<uint8_t> bytes = json::to_cbor(doc);
    const Key k = hashBytes(bytes.data(), bytes.size(), kDocRecord);
    if (!store.has(k))
        store.put(kDocRecord, k, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    return k;
}

/** A document as stored: meshes and big arrays stay keys. */
json getOutline(const Key& k, Store& store)
{
    std::optional<std::string> raw = store.get(k);
    if (!raw)
        throw std::runtime_error("the recorded state is missing from the history file");
    return parseCbor(*raw);
}

json getDoc(const Key& k, Store& store)
{
    json doc = getOutline(k, store);
    unpackBlobs(doc, store);
    return doc;
}

const json& member(const json& j, const char* key)
{
    static const json kNull;
    if (!j.is_object())
        return kNull;
    auto it = j.find(key);
    return it == j.end() ? kNull : *it;
}

/** The full path a document node has in the graph: its parent's path and its name. */
std::string nodeKey(const json& jn)
{
    const std::string parent = jn.is_object() && jn.contains("parent") ? jn["parent"].get<std::string>() : std::string();
    return (parent.empty() ? "|" : parent + "|") + jn.value("name", "");
}

std::string graphKey(const Graph& g, NodeId id)
{
    const NodeId p = g.parent(id);
    return (p == scene::kNoNode ? "|" : g.fullPath(p) + "|") + g.node(id)->name();
}

int64_t unixNow()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

const char* kindName(Kind k)
{
    switch (k)
    {
    case Kind::Edit: return "edit";
    case Kind::Undo: return "undo";
    case Kind::Redo: return "redo";
    case Kind::Replace: return "replace";
    case Kind::Opened: return "opened";
    }
    return "edit";
}

struct MeshJob
{
    size_t node = 0;
    std::string attr;
    scene::MeshPtr mesh;
    scene::paging::PagedPtr paged;
};

struct Job
{
    uint32_t state = 0;
    json doc;
    std::vector<MeshJob> meshes;
};

struct StateRec
{
    Key doc;
    bool ready = false;
    bool failed = false;
};

/** Top-level document sections a state carries besides its nodes. */
const char* const kSections[] = {"playback", "renderSettings", "scripts", "data", "poses", "pickers"};

json sectionsOf(const json& doc)
{
    json out = json::object();
    for (const char* s : kSections)
        if (doc.contains(s))
            out[s] = doc[s];
    return out;
}

/** Puts the document's sections in place where they differ from `was`. */
void applySections(const json& to, const json& was, bool playback, bool render)
{
    const auto differs = [&](const char* key) { return member(to, key) != member(was, key); };
    if (playback && differs("playback") && to.contains("playback"))
    {
        scene::anim::playback().fromJson(to["playback"]);
        scene::anim::playbackChanged();
    }
    if (render && differs("renderSettings"))
    {
        scene::renderSettings().fromJson(to.value("renderSettings", json::object()));
        scene::renderSettingsChanged();
    }
    if (differs("scripts"))
        scene::scripts::fromJson(to.value("scripts", json::array()));
    if (differs("data"))
        scene::data::fromJson(to.value("data", json::object()));
    if (differs("poses"))
        scene::poses::sceneFromJson(to.value("poses", json::array()));
    if (differs("pickers"))
        scene::picker::sceneFromJson(to.value("pickers", json::array()));
}

class Recorder;
Recorder& rec();

template <class F> void captureInto(std::vector<std::shared_ptr<UndoAction>>& sink, F&& f)
{
    UndoStack& u = UndoStack::get();
    u.beginCapture(&sink);
    try
    {
        f();
    }
    catch (...)
    {
        u.endCapture();
        throw;
    }
    u.endCapture();
}

class Recorder
{
public:
    bool on = false;
    bool byDefault = false;
    /** The open scene's own setting, saved with it; none follows byDefault. */
    std::optional<bool> choice;
    bool suspended = false;
    std::vector<Entry> entries;
    std::vector<uint32_t> prevOf;
    std::unordered_map<uint64_t, uint32_t> stateOf;
    uint32_t current = 0;
    uint64_t lastSid = 0;
    size_t lastUndo = 0;
    uint64_t lastTrimmed = 0;
    bool temporary = false;
    Store store;

    ~Recorder() { stopWorker(); }

    size_t stateCount()
    {
        std::scoped_lock lock(mStatesMutex);
        return mStates.size();
    }

    Key docKey(uint32_t s)
    {
        std::unique_lock lock(mStatesMutex);
        mStatesCv.wait(lock, [&] { return s >= mStates.size() || mStates[s].ready; });
        return s < mStates.size() ? mStates[s].doc : Key{};
    }

    /** The state's document with blobs restored; meshes stay {"$hm": key} for meshFor. */
    json doc(uint32_t s)
    {
        const Key k = docKey(s);
        if (!k)
            throw std::runtime_error("that state couldn't be recorded");
        for (auto it = mDocCache.begin(); it != mDocCache.end(); ++it)
            if (it->first == k)
            {
                mDocCache.splice(mDocCache.begin(), mDocCache, it);
                return *mDocCache.front().second;
            }
        auto d = std::make_shared<json>(getDoc(k, store));
        mDocCache.emplace_front(k, d);
        if (mDocCache.size() > 6)
            mDocCache.pop_back();
        return *d;
    }

    scene::MeshPtr meshFor(const Key& k, const scene::AttrDef& def)
    {
        if (auto it = mDecoded.find(k); it != mDecoded.end())
            if (scene::MeshPtr m = it->second.lock())
                return m;
        json j = getDoc(k, store);
        scene::PlugValue v = scene::fromJson(def, j);
        scene::MeshPtr m = std::get_if<scene::MeshPtr>(&v) ? std::get<scene::MeshPtr>(v) : nullptr;
        if (m)
        {
            mDecoded[k] = m;
            std::scoped_lock lock(mMemoMutex);
            mEncoded[m.get()] = {m, k};
        }
        return m;
    }

    /** Records the scene as it is now as a new state, written in the background. */
    uint32_t capture()
    {
        LILA_ZONE();
        std::vector<DeferredMesh> deferred;
        Job job;
        job.doc = serializeForHistory(deferred);
        for (const char* drop : {"writer", "time", "selection", "ui"})
            job.doc.erase(drop);
        for (DeferredMesh& d : deferred)
            job.meshes.push_back({d.node, d.attr, std::move(d.mesh), nullptr});
        json& nodes = job.doc["nodes"];
        for (size_t i = 0; i < nodes.size(); ++i)
            if (nodes[i].contains("attrs"))
                for (auto& [attr, v] : nodes[i]["attrs"].items())
                    if (v.is_object() && v.contains("$paged"))
                        job.meshes.push_back({i, attr, nullptr, scene::paging::take(v["$paged"].get<uint64_t>())});
        uint32_t s;
        {
            std::scoped_lock lock(mStatesMutex);
            s = uint32_t(mStates.size());
            mStates.push_back({});
        }
        prevOf.resize(s + 1, s);
        job.state = s;
        enqueue(std::move(job));
        return s;
    }

    /** Adds states read from a history file, already written. */
    uint32_t addStored(const Key& k)
    {
        std::scoped_lock lock(mStatesMutex);
        mStates.push_back({k, true, !k});
        prevOf.resize(mStates.size(), uint32_t(mStates.size() - 1));
        return uint32_t(mStates.size() - 1);
    }

    void dropLastState()
    {
        std::scoped_lock lock(mStatesMutex);
        if (!mStates.empty())
            mStates.pop_back();
        prevOf.resize(mStates.size());
    }

    void flush()
    {
        std::unique_lock lock(mQueueMutex);
        mIdleCv.wait(lock, [&] { return mQueue.empty() && !mBusy; });
    }

    void resetStates()
    {
        flush();
        std::scoped_lock lock(mStatesMutex);
        mStates.clear();
        mDocCache.clear();
        entries.clear();
        prevOf.clear();
        stateOf.clear();
        current = 0;
    }

    std::vector<Key> keys()
    {
        flush();
        std::scoped_lock lock(mStatesMutex);
        std::vector<Key> out;
        for (const StateRec& s : mStates)
            out.push_back(s.doc);
        return out;
    }

    void stopWorker()
    {
        {
            std::scoped_lock lock(mQueueMutex);
            mStop = true;
        }
        mQueueCv.notify_all();
        if (mWorker.joinable())
            mWorker.join();
        mStop = false;
    }

private:
    void enqueue(Job job)
    {
        {
            std::scoped_lock lock(mQueueMutex);
            mQueue.push_back(std::move(job));
            if (!mWorker.joinable())
                mWorker = std::thread([this] { run(); });
        }
        mQueueCv.notify_one();
    }

    void run()
    {
        for (;;)
        {
            Job job;
            {
                std::unique_lock lock(mQueueMutex);
                mQueueCv.wait(lock, [&] { return mStop || !mQueue.empty(); });
                if (mQueue.empty())
                    return;
                job = std::move(mQueue.front());
                mQueue.pop_front();
                mBusy = true;
            }
            Key k;
            try
            {
                k = write(job);
            }
            catch (const std::exception& e)
            {
                log::warn("undo history: a state couldn't be recorded: {}", e.what());
            }
            {
                std::scoped_lock lock(mStatesMutex);
                if (job.state < mStates.size())
                    mStates[job.state] = {k, true, !k};
            }
            mStatesCv.notify_all();
            {
                std::scoped_lock lock(mQueueMutex);
                mBusy = false;
            }
            mIdleCv.notify_all();
        }
    }

    Key meshKey(const MeshJob& mj)
    {
        const void* id = mj.mesh ? static_cast<const void*>(mj.mesh.get()) : static_cast<const void*>(mj.paged.get());
        if (!id)
            return {};
        {
            std::scoped_lock lock(mMemoMutex);
            if (auto it = mEncoded.find(id); it != mEncoded.end() && !it->second.owner.expired())
                return it->second.key;
        }
        scene::MeshPtr m = mj.mesh ? mj.mesh : mj.paged->get();
        if (!m)
            return {};
        const Key k = putDoc(scene::meshToJsonPacked(*m), store);
        std::scoped_lock lock(mMemoMutex);
        std::erase_if(mEncoded, [](const auto& e) { return e.second.owner.expired(); });
        if (mj.mesh)
            mEncoded[id] = {mj.mesh, k};
        else
            mEncoded[id] = {mj.paged, k};
        return k;
    }

    Key write(Job& job)
    {
        LILA_ZONE();
        json& nodes = job.doc["nodes"];
        for (const MeshJob& mj : job.meshes)
        {
            const Key k = meshKey(mj);
            json& attrs = nodes[mj.node]["attrs"];
            if (k)
                attrs[mj.attr] = json{{"$hm", k.toJson()}};
            else
                attrs.erase(mj.attr);
        }
        return putDoc(std::move(job.doc), store);
    }

    struct Memo
    {
        std::weak_ptr<const void> owner;
        Key key;
    };

    std::mutex mStatesMutex;
    std::condition_variable mStatesCv;
    std::deque<StateRec> mStates;
    std::list<std::pair<Key, std::shared_ptr<json>>> mDocCache;
    std::unordered_map<Key, std::weak_ptr<const geo::Mesh>, KeyHash> mDecoded;
    std::mutex mMemoMutex;
    std::unordered_map<const void*, Memo> mEncoded;

    std::mutex mQueueMutex;
    std::condition_variable mQueueCv, mIdleCv;
    std::deque<Job> mQueue;
    bool mBusy = false;
    bool mStop = false;
    std::thread mWorker;
};

Recorder& rec()
{
    // Never destroyed: the worker is joined at Shutdown, before static teardown.
    static auto& r = *new Recorder;
    return r;
}

/** Which nodes applyDoc leaves alone, whatever the documents say. */
enum class Keep : uint8_t
{
    Nothing,
    Stage,
    Look,
};

bool isKept(const std::string& type, Keep keep)
{
    return keep == Keep::Look ? isLookType(type) : keep == Keep::Stage && isStageType(type);
}

/** Whether a node is one of `pinned` or has one above it. */
bool isUnder(std::string key, const std::set<std::string>& pinned)
{
    if (!pinned.empty())
        for (; !key.empty(); key.resize(key.rfind('|')))
            if (pinned.contains(key))
                return true;
    return false;
}

bool hasMeshRef(const json& v) { return v.is_object() && v.contains("$hm"); }

/**
 * Turns the scene from document `from` (what it is now) into document `to` with ordinary undoable edits, matching
 * nodes by full path, so the same nodes stay where both documents have them. The pinned nodes, by their path in each
 * document, and whatever is under them stay as they are.
 */
void applyDoc(const json& from, const json& to, Keep keep, const std::set<std::string>& pinnedFrom = {}, const std::set<std::string>& pinnedTo = {})
{
    LILA_ZONE();
    Graph& g = Graph::current();
    Graph::Batch batch(g);
    Graph::AllowLoops loops(g);
    Recorder& r = rec();

    std::unordered_map<std::string, const json*> fromBy, toBy;
    for (const json& jn : member(from, "nodes"))
        fromBy[nodeKey(jn)] = &jn;
    for (const json& jn : member(to, "nodes"))
        toBy[nodeKey(jn)] = &jn;
    const auto heldFrom = [&](const json& jn) { return isKept(jn.value("type", ""), keep) || isUnder(nodeKey(jn), pinnedFrom); };
    const auto heldTo = [&](const json& jn) { return isKept(jn.value("type", ""), keep) || isUnder(nodeKey(jn), pinnedTo); };

    // Look nodes and their parents stay put.
    std::unordered_set<NodeId> kept;
    if (keep != Keep::Nothing)
        for (NodeId id : g.nodes())
            if (isKept(g.node(id)->type().name, keep))
                for (NodeId p = id; p != scene::kNoNode; p = g.parent(p))
                    kept.insert(p);

    const auto currentNodes = [&] {
        std::unordered_map<std::string, NodeId> out;
        for (NodeId id : g.nodes())
            if (const scene::Node* n = g.node(id); !g.unsaved(id) && n->referenceId() == 0)
                out[graphKey(g, id)] = id;
        return out;
    };
    std::unordered_map<std::string, NodeId> cur = currentNodes();

    const auto nodeOfPlug = [](const std::string& plug) { return plug.substr(0, plug.find('.')); };
    for (const std::string& key : pinnedFrom)
        if (auto it = cur.find(key); it != cur.end())
            for (NodeId p = it->second; p != scene::kNoNode; p = g.parent(p))
                kept.insert(p);
    // What drives a held node stays as it is.
    const auto heldPlug = [&](const std::string& plug, const auto& by, const auto& held) {
        auto it = by.find(nodeOfPlug(plug));
        return it != by.end() && held(*it->second);
    };
    using Conn = std::pair<std::string, std::string>;
    std::set<Conn> fc, tc;
    for (const json& c : member(from, "connections"))
        if (c.is_array() && c.size() == 2 && !heldPlug(c[1].get<std::string>(), fromBy, heldFrom))
            fc.insert(Conn(c[0].get<std::string>(), c[1].get<std::string>()));
    for (const json& c : member(to, "connections"))
        if (c.is_array() && c.size() == 2 && !heldPlug(c[1].get<std::string>(), toBy, heldTo))
            tc.insert(Conn(c[0].get<std::string>(), c[1].get<std::string>()));
    const auto wholeAttr = [](const std::string& plug) { return plug.substr(0, plug.find('[', plug.find('.') + 1)); };
    std::unordered_set<std::string> drivenInTo;
    for (const Conn& c : tc)
        drivenInTo.insert(wholeAttr(c.second));
    // Attrs left without their connection, by node: the documents leave their values out while they are driven.
    std::unordered_map<std::string, std::set<std::string>> freed;
    // Evaluating a driven input writes over the value it stored, so undo and redo put back the inputs at both ends.
    std::set<std::string> rewired;
    for (const Conn& c : fc)
        if (!tc.contains(c))
        {
            rewired.insert(nodeOfPlug(c.second));
            if (const std::string plug = wholeAttr(c.second); !drivenInTo.contains(plug))
                freed[nodeOfPlug(plug)].insert(plug.substr(plug.find('.') + 1));
        }
    for (const Conn& c : tc)
        if (!fc.contains(c))
            rewired.insert(nodeOfPlug(c.second));
    const auto recordRewired = [&] {
        for (const std::string& key : rewired)
            if (auto it = cur.find(key); it != cur.end() && g.node(it->second))
                g.recordInputs(it->second);
    };
    recordRewired();

    // Locks come off where anything on the node may change, and go back on as `to` has them at the end.
    for (const auto& [key, jn] : fromBy)
    {
        const json& locked = member(*jn, "locked");
        auto at = cur.find(key);
        if (!locked.is_array() || locked.empty() || at == cur.end() || heldFrom(*jn))
            continue;
        auto t = toBy.find(key);
        if (t != toBy.end() && member(*t->second, "locked") == locked && member(*t->second, "attrs") == member(*jn, "attrs"))
            continue;
        for (const json& plug : locked)
            try
            {
                g.setLocked(g.plug(g.fullPath(at->second) + "." + plug.get<std::string>()), false);
            }
            catch (const std::exception&)
            {
            }
    }

    for (const Conn& c : fc)
        if (!tc.contains(c))
            try
            {
                const scene::PlugRef dst = g.plug(c.second);
                if (auto src = g.source(dst); src && g.fullPlugName(*src) == c.first)
                    g.disconnect(dst);
            }
            catch (const std::exception&)
            {
            }

    std::vector<std::string> doomed;
    for (const auto& [key, jn] : fromBy)
    {
        if (heldFrom(*jn))
            continue;
        auto t = toBy.find(key);
        if (t == toBy.end() || t->second->value("type", "") != jn->value("type", ""))
            doomed.push_back(key);
    }
    std::ranges::sort(doomed, std::greater<>(), [](const std::string& k) { return std::ranges::count(k, '|'); });
    for (const std::string& key : doomed)
        if (auto it = cur.find(key); it != cur.end() && g.node(it->second) && !kept.contains(it->second))
            g.deleteNode(it->second);
    cur = currentNodes();

    std::vector<std::string> warnings;
    for (const json& jn : member(to, "nodes"))
    {
        if (heldTo(jn))
            continue;
        const std::string key = nodeKey(jn);
        const std::string name = jn.value("name", "");
        const scene::NodeType* t = scene::types::find(jn.value("type", ""));
        if (!t)
            continue;
        const json* was = nullptr;
        if (auto f = fromBy.find(key); f != fromBy.end())
            was = f->second;
        scene::Node* n = nullptr;
        bool fresh = false;
        if (auto it = cur.find(key); it != cur.end())
        {
            n = g.node(it->second);
            if (n->type().name != t->name)
                continue;
            if (was && was->value("type", "") != t->name)
                was = nullptr;
        }
        else
        {
            NodeId parent = scene::kNoNode;
            if (jn.contains("parent"))
            {
                auto p = cur.find(jn["parent"].get<std::string>());
                if (p == cur.end())
                {
                    warnings.push_back(name + ": parent missing");
                    continue;
                }
                parent = p->second;
            }
            n = g.createNode(*t, name, parent, false);
            cur[key] = n->id();
            fresh = true;
            was = nullptr;
        }
        const NodeId id = n->id();

        const json& wasUser = was ? member(*was, "userAttrs") : member(json(), "");
        const json& toUser = member(jn, "userAttrs");
        if (fresh || wasUser != toUser)
        {
            std::set<std::string> wanted;
            for (const json& def : toUser)
                wanted.insert(def.value("name", ""));
            if (wasUser.is_array())
                for (const json& def : wasUser)
                    if (const std::string an = def.value("name", ""); !wanted.contains(an))
                        if (int idx = g.node(id)->type().attrIndex(an); idx >= 0)
                            try
                            {
                                g.deleteAttr({id, idx, -1});
                            }
                            catch (const std::exception& e)
                            {
                                warnings.push_back(name + "." + an + ": " + e.what());
                            }
            if (toUser.is_array())
                for (const json& def : toUser)
                    try
                    {
                        const std::string an = def.value("name", "");
                        const int idx = g.node(id)->type().attrIndex(an);
                        if (idx < 0)
                            g.addAttr(id, scene::attrDefFromJson(def));
                        else if (scene::attrDefToJson(g.node(id)->type().attrs[size_t(idx)]) != def)
                            g.editAttr({id, idx, -1}, scene::attrDefFromJson(def));
                    }
                    catch (const std::exception& e)
                    {
                        warnings.push_back(name + ": user attribute: " + e.what());
                    }
        }

        const json& wasAttrs = was ? member(*was, "attrs") : member(json(), "");
        const json& toAttrs = member(jn, "attrs");
        const auto loose = freed.find(key);
        if (!fresh && wasAttrs == toAttrs && loose == freed.end())
            continue;
        const scene::NodeType& nt = g.node(id)->type();
        if (fresh)
            for (size_t i = 0; i < nt.attrs.size(); ++i)
                if (const scene::AttrDef& a = nt.attrs[i]; a.fileDefault && !(toAttrs.is_object() && toAttrs.contains(a.name)))
                    try
                    {
                        g.setValue({id, int(i), -1}, *a.fileDefault);
                    }
                    catch (const std::exception&)
                    {
                    }
        std::set<std::string> names;
        for (const json* attrs : {&wasAttrs, &toAttrs})
            if (attrs->is_object())
                for (const auto& [an, v] : attrs->items())
                    names.insert(an);
        if (loose != freed.end())
            names.insert(loose->second.begin(), loose->second.end());
        const std::string path = g.fullPath(id);
        for (const std::string& an : names)
        {
            const json* tv = toAttrs.is_object() && toAttrs.contains(an) ? &toAttrs[an] : nullptr;
            const json* wv = !fresh && wasAttrs.is_object() && wasAttrs.contains(an) ? &wasAttrs[an] : nullptr;
            if (tv && wv && *tv == *wv)
                continue;
            if (!tv && !wv && (loose == freed.end() || !loose->second.contains(an)))
                continue;
            int element = -1;
            const int idx = nt.fileAttrIndex(an, &element);
            if (idx < 0)
                continue;
            const scene::AttrDef& def = nt.attrs[size_t(idx)];
            try
            {
                if (!tv)
                {
                    if (drivenInTo.contains(path + "." + def.name))
                        continue;
                    if (def.flags & scene::AttrArray)
                    {
                        if (wv && wv->is_object())
                            for (const auto& [index, ev] : wv->items())
                                g.removeElement({id, idx, -1, std::stoi(index)});
                    }
                    else if (element >= 0)
                        g.removeElement({id, idx, -1, element});
                    else
                        g.setValue({id, idx, -1}, def.storedDefault());
                    continue;
                }
                if (def.flags & scene::AttrArray)
                {
                    for (const auto& [index, ev] : tv->items())
                        if (!wv || !wv->is_object() || !wv->contains(index) || (*wv)[index] != ev)
                            g.setValue({id, idx, -1, std::stoi(index)}, scene::fromJson(def, ev));
                    if (wv && wv->is_object())
                        for (const auto& [index, ev] : wv->items())
                            if (!tv->contains(index))
                                g.removeElement({id, idx, -1, std::stoi(index)});
                    continue;
                }
                scene::PlugValue v = hasMeshRef(*tv) ? scene::PlugValue(r.meshFor(Key::fromJson((*tv)["$hm"]), def)) : scene::fromJson(def, *tv);
                g.setValue({id, idx, -1, element}, std::move(v));
            }
            catch (const std::exception& e)
            {
                warnings.push_back(name + "." + an + ": " + e.what());
            }
        }
    }

    for (const Conn& c : tc)
        try
        {
            const scene::PlugRef src = g.plug(c.first), dst = g.plug(c.second);
            if (auto s = g.source(dst); s && *s == src)
                continue;
            g.connect(src, dst, (g.attr(dst).flags & scene::AttrInherits) != 0);
        }
        catch (const std::exception& e)
        {
            warnings.push_back(std::string("connection: ") + e.what());
        }

    for (const auto& [key, jn] : toBy)
    {
        const json& locked = member(*jn, "locked");
        auto at = cur.find(key);
        if (!locked.is_array() || at == cur.end() || heldTo(*jn))
            continue;
        for (const json& plug : locked)
            try
            {
                const scene::PlugRef p = g.plug(g.fullPath(at->second) + "." + plug.get<std::string>());
                if (!g.isLocked(p))
                    g.setLocked(p, true);
            }
            catch (const std::exception&)
            {
            }
    }
    recordRewired();
    if (member(from, "references") != member(to, "references"))
        warnings.push_back("references changed in between, so they stay as they are now");
    for (const std::string& w : warnings)
        log::warn("undo history: {}", w);
}

/** A step brought back from a history file: moves the scene between two recorded states. */
struct StateAction final : UndoAction
{
    uint32_t from, to;
    std::vector<std::shared_ptr<UndoAction>> edits;
    json fromSections, toSections;
    enum class Dir : uint8_t
    {
        None,
        Forward,
        Backward,
    } dir = Dir::None;

    StateAction(uint32_t f, uint32_t t) : from(f), to(t) {}

    void go(bool forward)
    {
        if (dir == Dir::None)
        {
            Recorder& r = rec();
            json a = r.doc(forward ? from : to), b = r.doc(forward ? to : from);
            fromSections = sectionsOf(forward ? a : b);
            toSections = sectionsOf(forward ? b : a);
            captureInto(edits, [&] { applyDoc(a, b, Keep::Nothing); });
            dir = forward ? Dir::Forward : Dir::Backward;
        }
        else if ((dir == Dir::Forward) == forward)
            for (auto& e : edits)
                e->redo();
        else
            for (auto& e : std::views::reverse(edits))
                e->undo();
        // Render settings change without undo steps, so a restored step leaves them alone too.
        applySections(forward ? toSections : fromSections, forward ? fromSections : toSections, true, false);
    }

    void undo() override
    {
        try
        {
            go(false);
        }
        catch (const std::exception& e)
        {
            log::warn("undo history: {}", e.what());
        }
    }
    void redo() override
    {
        try
        {
            go(true);
        }
        catch (const std::exception& e)
        {
            log::warn("undo history: {}", e.what());
        }
    }
    size_t bytes() const override
    {
        size_t n = sizeof(*this);
        for (const auto& e : edits)
            n += e->bytes();
        return n;
    }
    void sharedBytes(UndoShared& s) const override
    {
        for (const auto& e : edits)
            e->sharedBytes(s);
    }
};

void appendEntry(uint32_t state, Kind kind, std::string label)
{
    rec().entries.push_back({state, kind, unixNow(), std::move(label)});
}

void syncStack()
{
    Recorder& r = rec();
    UndoStack& u = UndoStack::get();
    r.lastSid = u.stateId();
    r.lastUndo = u.undoCount();
    r.lastTrimmed = u.trimmed();
}

void onStackChanged()
{
    Recorder& r = rec();
    UndoStack& u = UndoStack::get();
    if (!r.on || r.suspended || u.chunkOpen() || io::loading())
        return;
    const uint64_t sid = u.stateId();
    const size_t count = u.undoCount();
    const uint64_t trimmed = u.trimmed();
    if (sid == r.lastSid)
    {
        r.lastUndo = count;
        r.lastTrimmed = trimmed;
        return;
    }
    if (auto it = r.stateOf.find(sid); it != r.stateOf.end())
    {
        const bool back = count < r.lastUndo;
        appendEntry(it->second, back ? Kind::Undo : Kind::Redo, back ? u.redoLabel() : u.undoLabel());
        r.current = it->second;
    }
    else
    {
        const bool grew = count + (trimmed - r.lastTrimmed) > r.lastUndo;
        const uint32_t s = r.capture();
        r.prevOf[s] = grew ? r.current : r.prevOf[r.current];
        r.stateOf[sid] = s;
        appendEntry(s, grew ? Kind::Edit : Kind::Replace, u.undoLabel());
        r.current = s;
    }
    r.lastSid = sid;
    r.lastUndo = count;
    r.lastTrimmed = trimmed;
}

json manifest()
{
    Recorder& r = rec();
    UndoStack& u = UndoStack::get();
    json states = json::array();
    for (const Key& k : r.keys())
        states.push_back(k.toJson());
    json timeline = json::array();
    for (const Entry& e : r.entries)
        timeline.push_back(json::array({e.state, kindName(e.kind), e.time, e.label}));
    json steps = json::array();
    std::optional<uint32_t> base;
    const std::vector<UndoStack::Step> all = u.steps();
    for (size_t i = 0; i < u.undoCount() && i < all.size(); ++i)
    {
        if (all[i].selectionOnly)
            continue;
        auto it = r.stateOf.find(all[i].id);
        if (it == r.stateOf.end())
        {
            // A step from before recording began: the stack can only come back from the first recorded one on.
            steps.clear();
            base.reset();
            continue;
        }
        if (!base)
            base = r.prevOf[it->second];
        steps.push_back(json::array({all[i].label, it->second}));
    }
    return {{"lila", 1},
            {"states", std::move(states)},
            {"timeline", std::move(timeline)},
            {"stack", {{"base", base ? json(*base) : json(r.current)}, {"steps", std::move(steps)}}},
            {"current", r.current}};
}

constexpr uint32_t kNoState = UINT32_MAX;
/** What each state was made from (kNoState for none) and the entry that made it. */
using Origins = std::unordered_map<uint32_t, std::pair<uint32_t, size_t>>;

/** A jump across many steps is one entry, so the steps between come from here and not from the entries' order. */
Origins origins()
{
    const std::vector<Entry>& entries = rec().entries;
    Origins made;
    uint32_t prev = kNoState;
    for (size_t i = 0; i < entries.size(); ++i)
    {
        const Entry& e = entries[i];
        if (!made.contains(e.state))
        {
            uint32_t from = prev;
            if (e.kind == Kind::Replace && made.contains(prev))
                from = made[prev].first;
            made[e.state] = {from, i};
        }
        prev = e.state;
    }
    return made;
}

using Keys = std::set<std::string>;
using NodesByKey = std::map<std::string, const json*>;
/** Node to the nodes driving it, by key. */
using Sources = std::multimap<std::string, std::string>;

NodesByKey nodesByKey(const json& doc)
{
    NodesByKey out;
    for (const json& jn : member(doc, "nodes"))
        out[nodeKey(jn)] = &jn;
    return out;
}

Sources sourcesOf(const json& doc)
{
    Sources out;
    for (const json& c : member(doc, "connections"))
        if (c.is_array() && c.size() == 2)
        {
            const std::string src = c[0].get<std::string>(), dst = c[1].get<std::string>();
            out.emplace(dst.substr(0, dst.find('.')), src.substr(0, src.find('.')));
        }
    return out;
}

/**
 * Where nodes of one state are in a neighbouring one, by key: the same path, else the node that appeared as this one
 * went, which is this one renamed or reparented. Nodes the other state lacks are left out.
 */
std::map<std::string, std::string> follow(const Keys& keys, const NodesByKey& from, const NodesByKey& to)
{
    std::map<std::string, std::string> out;
    Keys taken;
    const auto put = [&](const std::string& key, const std::string& at) {
        out[key] = at;
        taken.insert(at);
    };
    // Parents sort before their children, so a child looks under its parent's new path first.
    for (const std::string& key : keys)
    {
        auto f = from.find(key);
        if (f == from.end())
            continue;
        const json& was = *f->second;
        const auto same = [&](const json& jn) { return jn.value("type", "") == was.value("type", ""); };
        if (auto t = to.find(key); t != to.end() && same(*t->second))
        {
            put(key, key);
            continue;
        }
        const std::string parent = was.value("parent", ""), name = was.value("name", "");
        if (auto p = out.find(parent); p != out.end())
            if (auto t = to.find(p->second + "|" + name); t != to.end() && same(*t->second))
            {
                put(key, t->first);
                continue;
            }
        const std::string *moved = nullptr, *renamed = nullptr;
        for (const auto& [k, jn] : to)
        {
            if (from.contains(k) || taken.contains(k) || !same(*jn))
                continue;
            if (!moved && jn->value("name", "") == name)
                moved = &k;
            if (!renamed && jn->value("parent", "") == parent && member(*jn, "attrs") == member(was, "attrs"))
                renamed = &k;
        }
        if (moved || renamed)
            put(key, moved ? *moved : *renamed);
    }
    return out;
}

/** The nodes outside the hierarchy that feed `keys`, through any number of others: generators, modifiers, textures. */
Keys feeders(const NodesByKey& by, const Sources& sources, const Keys& keys)
{
    Keys out;
    std::vector<std::string> open(keys.begin(), keys.end());
    while (!open.empty())
    {
        const std::string key = std::move(open.back());
        open.pop_back();
        for (auto [it, end] = sources.equal_range(key); it != end; ++it)
            if (auto n = by.find(it->second); n != by.end() && !keys.contains(it->second))
                if (const scene::NodeType* t = scene::types::find(n->second->value("type", "")); t && !t->dag && out.insert(it->second).second)
                    open.push_back(it->second);
    }
    return out;
}

Keys subtree(const NodesByKey& by, const std::string& root)
{
    Keys out;
    for (const auto& [key, jn] : by)
        if (key == root || key.starts_with(root + "|"))
            out.insert(key);
    return out;
}

/** The materials `keys` use, by the names their meshes and slot lists hold. */
Keys materialsOf(const NodesByKey& by, const Keys& keys)
{
    Keys names;
    std::string text;
    for (const std::string& key : keys)
        if (const json& attrs = member(*by.at(key), "attrs"); attrs.is_object())
            for (const auto& [attr, v] : attrs.items())
                if (v.is_string())
                    text += v.get<std::string>() + "\n";
                else if (hasMeshRef(v))
                    if (const scene::MeshPtr m = scene::meshFromJson(getDoc(Key::fromJson(v["$hm"]), rec().store)))
                        names.insert(m->materialNames().begin(), m->materialNames().end());
    Keys out;
    for (const auto& [key, jn] : by)
        if (const std::string name = jn->value("name", ""); jn->value("type", "") == "material" && (names.contains(name) || text.find(name) != std::string::npos))
            out.insert(key);
    return out;
}

/** What a replay holds still: the objects set to alwaysInTimelapse, what's under them and what makes them look as they do. */
Keys pinnedNow(const json& doc)
{
    Graph& g = Graph::current();
    const NodesByKey by = nodesByKey(doc);
    Keys out;
    for (NodeId id : g.nodes())
        if (scene::objectDisplay::self(g, id, scene::objectDisplay::State::InTimelapse))
            out.merge(subtree(by, graphKey(g, id)));
    if (out.empty())
        return out;
    const Sources sources = sourcesOf(doc);
    out.merge(feeders(by, sources, out));
    out.merge(materialsOf(by, out));
    out.merge(feeders(by, sources, out));
    return out;
}

Kind kindFromName(const std::string& s)
{
    for (Kind k : {Kind::Edit, Kind::Undo, Kind::Redo, Kind::Replace, Kind::Opened})
        if (s == kindName(k))
            return k;
    return Kind::Edit;
}

void closeStore()
{
    Recorder& r = rec();
    r.resetStates();
    const fs::path was = r.store.path();
    const bool drop = r.temporary || r.store.unsaved();
    r.store.close();
    if (drop && !was.empty())
    {
        std::error_code ec;
        fs::remove(was, ec);
    }
    r.temporary = false;
}

/** Removes untitled histories a crash left. One another Lila has open can't be removed, so it stays. */
void sweepUntitled()
{
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(history::baseDir("undo") / "untitled", ec))
        if (e.path().extension() == ".lilahistory")
        {
            std::error_code ignored;
            fs::remove(e.path(), ignored);
        }
}

/**
 * Whether the scene as it opened is the work a state recorded. Render settings don't count, since they change without
 * undo steps, and meshes compare as they load, which numbers their edges afresh.
 */
bool sameWork(uint32_t opened, uint32_t recorded)
{
    Recorder& r = rec();
    if (r.docKey(opened) == r.docKey(recorded))
        return true;
    json x = r.doc(opened), y = r.doc(recorded);
    x.erase("renderSettings");
    y.erase("renderSettings");
    if (x["nodes"].size() != y["nodes"].size())
        return false;
    for (size_t i = 0; i < y["nodes"].size(); ++i)
    {
        const json& there = member(x["nodes"][i], "attrs");
        if (json& node = y["nodes"][i]; node.contains("attrs"))
            for (auto& [attr, v] : node["attrs"].items())
                if (hasMeshRef(v) && hasMeshRef(member(there, attr.c_str())) && there[attr] != v)
                    v["$hm"] = putDoc(scene::meshToJsonPacked(*scene::meshFromJson(getDoc(Key::fromJson(v["$hm"]), r.store))), r.store).toJson();
    }
    return x == y;
}

/**
 * Starts recording the open scene into its history file, reading what an earlier session recorded there. With
 * restoreStack the recorded steps go back onto the (fresh) undo stack.
 */
void start(bool restoreStack)
{
    LILA_ZONE();
    Recorder& r = rec();
    closeStore();
    const fs::path scene = io::currentPath();
    const fs::path file = storeFor(scene);
    if (scene.empty())
        sweepUntitled();
    std::string err;
    if (!r.store.open(file, &err))
    {
        r.store.close();
        throw std::runtime_error(err);
    }
    r.temporary = scene.empty();

    const json m = r.store.manifest();
    std::optional<uint32_t> saved;
    if (m.is_object() && m.contains("states"))
    {
        for (const json& k : m["states"])
            r.addStored(Key::fromJson(k));
        const uint32_t n = uint32_t(r.stateCount());
        for (const json& e : member(m, "timeline"))
            if (e.is_array() && e.size() == 4 && e[0].get<uint32_t>() < n)
                r.entries.push_back({e[0].get<uint32_t>(), kindFromName(e[1].get<std::string>()), e[2].get<int64_t>(), e[3].get<std::string>()});
        if (const uint32_t c = m.value("current", uint32_t(0)); c < n)
            saved = c;
    }

    // The scene as it opened: the saved state when nothing changed it since.
    const uint32_t opened = r.capture();
    uint32_t now = opened;
    if (saved && sameWork(opened, *saved))
    {
        r.dropLastState();
        now = *saved;
    }
    else
        appendEntry(opened, Kind::Opened, r.entries.empty() ? "Start" : "Opened");
    r.current = now;

    UndoStack& u = UndoStack::get();
    r.stateOf[u.stateId()] = now;
    if (restoreStack && saved && u.undoCount() == 0 && u.redoCount() == 0)
    {
        r.suspended = true;
        // A recovered scene opens modified and has to stay so.
        const bool wasModified = io::modified();
        const json& stack = member(m, "stack");
        uint32_t prev = stack.value("base", *saved);
        const uint32_t n = uint32_t(r.stateCount());
        std::vector<std::pair<std::string, uint32_t>> steps;
        for (const json& s : member(stack, "steps"))
            if (s.is_array() && s.size() == 2 && s[1].get<uint32_t>() < n)
                steps.push_back({s[0].get<std::string>(), s[1].get<uint32_t>()});
        if (now != *saved)
            steps.push_back({"Opened", now});
        if (prev < n)
        {
            r.stateOf.erase(u.stateId());
            r.stateOf[u.stateId()] = prev;
            for (const auto& [label, s] : steps)
            {
                if (r.docKey(prev) == r.docKey(s))
                    continue;
                u.pushStep(label, std::make_unique<StateAction>(prev, s));
                r.stateOf[u.newestId()] = s;
                r.prevOf[s] = prev;
                prev = s;
            }
            if (u.undoCount() == 0)
            {
                r.stateOf.clear();
                r.stateOf[u.stateId()] = now;
            }
        }
        r.suspended = false;
        if (!wasModified)
            io::markClean();
    }
    syncStack();
    r.on = true;
}

/** Starts recording a scene just opened or made, if it or the default asks for it. */
void autoStart(bool restoreStack)
{
    Recorder& r = rec();
    if (r.on || !r.choice.value_or(r.byDefault))
        return;
    try
    {
        start(restoreStack);
    }
    catch (const std::exception& e)
    {
        log::warn("undo history: {}", e.what());
    }
}

void writeManifest()
{
    Recorder& r = rec();
    if (!r.on || !r.store.isOpen())
        return;
    r.store.putManifest(manifest());
}

void onSaved(const fs::path& path)
{
    Recorder& r = rec();
    if (!r.on)
        return;
    const fs::path target = storeFor(path);
    std::error_code ec;
    if (r.store.path() != target)
    {
        r.flush();
        const fs::path was = r.store.path();
        // States and timeline stay in memory. Only the file moves under the scene's new name.
        fs::create_directories(target.parent_path(), ec);
        r.store.close();
        fs::copy_file(was, target, fs::copy_options::overwrite_existing, ec);
        if (ec)
            log::warn("undo history: can't copy to {}: {}", target.string(), ec.message());
        if (r.temporary)
            fs::remove(was, ec);
        r.temporary = false;
        std::string err;
        if (!r.store.open(target, &err))
        {
            log::warn("undo history: {}", err);
            r.on = false;
            return;
        }
    }
    writeManifest();
}
} // namespace

bool recording() { return rec().on; }

void setRecording(bool on)
{
    Recorder& r = rec();
    if (on == r.on)
        return;
    if (on)
        start(false);
    else
    {
        if (!io::currentPath().empty() && !io::modified())
            writeManifest();
        r.on = false;
        closeStore();
    }
    r.choice = on == r.byDefault ? std::nullopt : std::optional(on);
    io::uiChanged(kSection);
    events::send({.type = events::Event::UndoStackChanged});
}

void setRecordByDefault(bool on)
{
    Recorder& r = rec();
    if (std::exchange(r.byDefault, on) == on || !on || io::loading())
        return;
    autoStart(false);
    events::send({.type = events::Event::UndoStackChanged});
}

void deleteHistory()
{
    Recorder& r = rec();
    const fs::path file = r.on ? r.store.path() : storeFor(io::currentPath());
    r.on = false;
    r.choice = r.byDefault ? std::optional(false) : std::nullopt;
    closeStore();
    std::error_code ec;
    if (!io::currentPath().empty())
        fs::remove(file, ec);
    io::uiChanged(kSection);
    events::send({.type = events::Event::UndoStackChanged});
}

std::vector<Entry> timeline() { return rec().entries; }

std::vector<size_t> progression(bool undone)
{
    Recorder& r = rec();
    const Origins made = origins();
    const uint32_t prev = r.entries.empty() ? kNoState : r.entries.back().state;

    std::vector<size_t> path;
    if (undone)
    {
        for (size_t i = 0; i < r.entries.size(); ++i)
            path.push_back(i);
        if (prev != r.current && made.contains(r.current))
            path.push_back(made.at(r.current).second);
    }
    else
    {
        for (uint32_t s = r.current; made.contains(s); s = made.at(s).first)
            path.push_back(made.at(s).second);
        std::ranges::reverse(path);
    }
    std::vector<size_t> out;
    Key last;
    for (size_t p : path)
        if (const Key k = r.docKey(r.entries[p].state); k && !(k == last))
        {
            out.push_back(p);
            last = k;
        }
    return out;
}

Latest::Latest()
{
    Recorder& r = rec();
    UndoStack& u = UndoStack::get();
    mPosition = u.undoCount();
    if (!r.on || u.chunkOpen() || !u.redoCount())
        return;
    onStackChanged();
    // Steps from before recording began aren't in the timeline, so there is nothing to go forward to.
    const std::vector<UndoStack::Step> steps = u.steps();
    const auto last = std::find_if(steps.rbegin(), steps.rend(), [](const UndoStack::Step& s) { return !s.selectionOnly; });
    if (last == steps.rend() || !r.stateOf.contains(last->id))
        return;
    go(steps.size());
    mMoved = true;
}

Latest::~Latest()
{
    if (mMoved)
        go(mPosition);
}

void Latest::go(size_t position)
{
    Recorder& r = rec();
    UndoStack& u = UndoStack::get();
    r.suspended = true;
    u.jumpTo(position);
    r.suspended = false;
    if (auto it = r.stateOf.find(u.stateId()); it != r.stateOf.end())
        r.current = it->second;
    syncStack();
}

fs::path storePath() { return rec().on ? rec().store.path() : fs::path(); }

fs::path storeFor(const fs::path& scene)
{
    const fs::path base = history::baseDir("undo");
    if (scene.empty())
        return base / "untitled" / (history::timestamp() + ".lilahistory");
    return history::folderFor(base, scene, Workspace::get().root()) / (history::stemFor(scene) + ".lilahistory");
}

uint64_t storeBytes() { return rec().on ? rec().store.bytes() : 0; }

void flush() { rec().flush(); }


bool isStageType(const std::string& type)
{
    const scene::NodeType* t = scene::types::find(type);
    return t && (t->isA("camera") || t->isA("turntable"));
}

bool isLookType(const std::string& type)
{
    const scene::NodeType* t = scene::types::find(type);
    return isStageType(type) || (t && (t->isA("light") || t->isA("postProcess")));
}

namespace
{
/** The scene's document as it is now and its key, without adding a state. */
std::pair<Key, json> sceneNow()
{
    Recorder& r = rec();
    // Animated values are stored as last evaluated, which can be at another time.
    Graph::current().evaluate();
    const uint32_t s = r.capture();
    const Key k = r.docKey(s);
    json doc = r.doc(s);
    r.flush();
    r.dropLastState();
    return {k, std::move(doc)};
}
} // namespace

namespace
{
/** The first few things two documents differ in, for the log: "Curve1.translate, Sweep". */
std::string differences(const json& was, const json& is)
{
    std::vector<std::string> out;
    const NodesByKey a = nodesByKey(was), b = nodesByKey(is);
    for (const auto& [key, jn] : a)
    {
        const auto it = b.find(key);
        if (it == b.end())
        {
            out.push_back(key + " (gone)");
            continue;
        }
        if (*jn == *it->second)
            continue;
        const json x = jn->value("attrs", json::object()), y = it->second->value("attrs", json::object());
        const size_t before = out.size();
        for (const auto& [attr, v] : x.items())
            if (!y.contains(attr) || y[attr] != v)
                out.push_back(key + "." + attr);
        for (const auto& [attr, v] : y.items())
            if (!x.contains(attr))
                out.push_back(key + "." + attr);
        if (out.size() == before)
            out.push_back(key);
    }
    for (const auto& [key, jn] : b)
        if (!a.contains(key))
            out.push_back(key + " (new)");
    for (const auto& [name, v] : was.items())
        if (name != "nodes" && (!is.contains(name) || is[name] != v))
            out.push_back(name);
    std::string text;
    for (size_t i = 0; i < std::min<size_t>(out.size(), 6); ++i)
        text += (i ? ", " : "") + out[i];
    return out.size() > 6 ? text + std::format(" and {} more", out.size() - 6) : text;
}
} // namespace

struct Replay::Impl
{
    bool keepLook = true;
    Key finalKey;
    Key shownKey;
    json finalDoc;
    json shownSections;
    std::vector<std::shared_ptr<UndoAction>> edits;
    bool wasModified = false;
    /** Unkeyed values on driven channels, which a state without the connection drops. */
    std::vector<std::pair<scene::PlugRef, scene::PlugValue>> held;
    /** The pinned nodes' paths now, and in each state looked at so far, followed there from now. */
    Keys pinnedKeys;
    std::unordered_map<uint32_t, Keys> pinned;
    std::unordered_map<uint32_t, std::string> pictures;
    Origins made;

    const Keys& pinnedIn(uint32_t state)
    {
        if (pinnedKeys.empty())
            return pinnedKeys;
        Recorder& r = rec();
        const auto toStart = [&](uint32_t s) {
            std::vector<uint32_t> chain;
            for (; s != kNoState; s = made.contains(s) ? made.at(s).first : kNoState)
                chain.push_back(s);
            return chain;
        };
        // Back from the current state to the last one both came from, then on to the one asked for.
        std::vector<uint32_t> way = toStart(r.current), on = toStart(state);
        while (way.size() > 1 && on.size() > 1 && way[way.size() - 2] == on[on.size() - 2] && way.back() == on.back())
        {
            way.pop_back();
            on.pop_back();
        }
        way.insert(way.end(), on.rbegin() + 1, on.rend());
        size_t at = 0;
        for (size_t i = 0; i < way.size(); ++i)
            if (pinned.contains(way[i]))
                at = i;
        for (; at + 1 < way.size(); ++at)
        {
            const json a = getOutline(r.docKey(way[at]), r.store), b = getOutline(r.docKey(way[at + 1]), r.store);
            Keys next;
            for (const auto& [was, is] : follow(pinned[way[at]], nodesByKey(a), nodesByKey(b)))
                next.insert(is);
            pinned[way[at + 1]] = std::move(next);
        }
        return pinned[state];
    }

    void back()
    {
        // Whatever the scene records in answer to this isn't an edit of the user's.
        std::vector<std::shared_ptr<UndoAction>> ignored;
        captureInto(ignored, [&] {
            for (auto& e : std::views::reverse(edits))
                e->undo();
        });
        edits.clear();
        Graph::current().holdAgain(held);
        applySections(sectionsOf(finalDoc), shownSections, !keepLook, !keepLook);
        shownSections = sectionsOf(finalDoc);
        shownKey = finalKey;
    }
};

Replay::Replay(bool keepLook) : m(std::make_unique<Impl>())
{
    Recorder& r = rec();
    if (!r.on)
        throw std::runtime_error("this scene isn't recording its undo history");
    if (UndoStack::get().chunkOpen())
        throw std::runtime_error("finish the current edit first");
    onStackChanged();
    r.flush();
    m->keepLook = keepLook;
    // The scene as it is, which can hold changes made without an undo step, such as render settings.
    std::tie(m->finalKey, m->finalDoc) = sceneNow();
    m->shownKey = m->finalKey;
    m->pinnedKeys = pinnedNow(m->finalDoc);
    m->pinned[r.current] = m->pinnedKeys;
    m->made = origins();
    m->shownSections = sectionsOf(m->finalDoc);
    m->wasModified = io::modified();
    m->held = Graph::current().heldValues();
    r.suspended = true;
}

Replay::~Replay()
{
    try
    {
        m->back();
        if (auto [key, doc] = sceneNow(); key != m->finalKey)
        {
            log::warn("undo history: the scene came back different after the replay, so it was rebuilt from its recording ({})",
                      differences(m->finalDoc, doc));
            std::vector<std::shared_ptr<UndoAction>> ignored;
            captureInto(ignored, [&] { applyDoc(doc, m->finalDoc, Keep::Nothing); });
            applySections(m->finalDoc, doc, true, true);
        }
    }
    catch (const std::exception& e)
    {
        log::warn("undo history: putting the scene back: {}", e.what());
    }
    rec().suspended = false;
    if (!m->wasModified)
        io::markClean();
}

void Replay::show(size_t entry)
{
    Recorder& r = rec();
    if (entry >= r.entries.size())
        throw std::runtime_error("no timeline entry " + std::to_string(entry));
    const uint32_t s = r.entries[entry].state;
    const Key k = r.docKey(s);
    if (k == m->shownKey)
        return;
    m->back();
    if (k == m->finalKey)
        return;
    json target = r.doc(s);
    const Keys& held = m->pinnedIn(s);
    captureInto(m->edits, [&] { applyDoc(m->finalDoc, target, m->keepLook ? Keep::Look : Keep::Stage, m->pinnedKeys, held); });
    applySections(target, m->shownSections, !m->keepLook, !m->keepLook);
    m->shownSections = sectionsOf(target);
    m->shownKey = k;
}

std::string Replay::picture(size_t entry)
{
    Recorder& r = rec();
    const uint32_t s = r.entries.at(entry).state;
    if (auto it = m->pictures.find(s); it != m->pictures.end())
        return it->second;
    const json doc = getOutline(r.docKey(s), r.store);
    const Keep keep = m->keepLook ? Keep::Look : Keep::Stage;
    const Keys& pinned = m->pinnedIn(s);
    const NodesByKey by = nodesByKey(doc);
    Keys held, groups;
    for (const auto& [key, jn] : by)
        if (const std::string type = jn->value("type", ""); isKept(type, keep) || isUnder(key, pinned))
            held.insert(key);
        else if (type == "transform")
            groups.insert(key);
    // A group shows only in where it puts what it holds, so one around nothing but held nodes doesn't count.
    Keys empty = groups;
    for (const auto& [key, jn] : by)
        if (!held.contains(key) && !groups.contains(key))
            for (std::string up = key; !up.empty(); up.resize(up.rfind('|')))
                empty.erase(up);
    held.merge(empty);
    std::set<std::string> parts; // sorted, since node order says nothing about the picture
    for (const auto& [key, jn] : by)
        if (!held.contains(key))
            parts.insert(jn->dump());
    for (const json& c : member(doc, "connections"))
        if (const std::string dst = c[1].get<std::string>(); !held.contains(dst.substr(0, dst.find('.'))))
            parts.insert(c.dump());
    std::string text = member(doc, "data").dump();
    if (!m->keepLook)
        text += member(doc, "renderSettings").dump();
    for (const std::string& p : parts)
        text += p;
    return m->pictures[s] = hashBytes(text.data(), text.size(), 0).toJson().dump();
}

std::vector<RecordedObject> recordedObjects(bool all)
{
    LILA_ZONE();
    Recorder& r = rec();
    Graph& g = Graph::current();
    if (!r.on)
        return {};
    r.flush();
    Keys here;
    for (NodeId id : g.nodes())
        if (!g.unsaved(id))
            here.insert(graphKey(g, id));

    struct Seen
    {
        RecordedObject object;
        Key last;
    };
    std::map<std::string, Seen> seen;
    Keys moved;
    const Origins made = origins();
    progress::Scope scope("Reading history", double(r.entries.size()), progress::Cancellable);
    // A state usually follows the one just read.
    std::pair<Key, std::shared_ptr<const json>> previous;
    const auto outline = [&](const Key& k) {
        return previous.first == k && previous.second ? previous.second : std::make_shared<const json>(getOutline(k, r.store));
    };
    for (size_t i = 0; i < r.entries.size(); ++i)
    {
        scope.checkCancel();
        scope.step();
        const Entry& e = r.entries[i];
        const auto [from, madeAt] = made.at(e.state);
        const Key k = r.docKey(e.state);
        if (madeAt != i || !k)
            continue;
        const std::shared_ptr<const json> doc = outline(k);
        const NodesByKey by = nodesByKey(*doc);
        const Sources sources = sourcesOf(*doc);
        // An object's content is its own, what feeds it and everything under it.
        std::map<std::string, std::string> content;
        for (const auto& [key, jn] : by)
        {
            const scene::NodeType* t = scene::types::find(jn->value("type", ""));
            if (!t || !t->dag)
                continue;
            std::string own = jn->dump();
            for (const std::string& f : feeders(by, sources, {key}))
                own += by.at(f)->dump();
            const Key h = hashBytes(own.data(), own.size(), 0);
            for (std::string up = key; !up.empty(); up.resize(up.rfind('|')))
                content[up].append(reinterpret_cast<const char*>(&h), sizeof(h));
        }
        for (const auto& [key, hashes] : content)
            if (auto n = by.find(key); n != by.end())
            {
                Seen& s = seen[key];
                s.object.path = key;
                s.object.type = n->second->value("type", "");
                if (const Key h = hashBytes(hashes.data(), hashes.size(), 0); !(h == s.last))
                {
                    s.last = h;
                    s.object.versions.push_back({i, e.time, e.label});
                }
            }
        if (const Key fromKey = from == kNoState ? Key{} : r.docKey(from))
        {
            const std::shared_ptr<const json> before = outline(fromKey);
            const NodesByKey was = nodesByKey(*before);
            Keys gone;
            for (const auto& [key, jn] : was)
                if (!by.contains(key))
                    gone.insert(key);
            for (const auto& [old, now] : follow(gone, was, by))
                moved.insert(old);
        }
        previous = {k, doc};
    }

    std::vector<RecordedObject> out;
    for (auto& [key, s] : seen)
    {
        s.object.missing = !here.contains(key);
        const std::string parent = key.substr(0, key.rfind('|'));
        const bool top = parent.empty() || (s.object.missing && here.contains(parent));
        if (top && (s.object.missing ? !moved.contains(key) : all))
            out.push_back(std::move(s.object));
    }
    std::ranges::stable_sort(out, std::greater<>(), [](const RecordedObject& o) { return o.versions.back().entry; });
    return out;
}

NodeId bringBackObject(const std::string& path, size_t entry)
{
    LILA_ZONE();
    Recorder& r = rec();
    Graph& g = Graph::current();
    if (!r.on)
        throw std::runtime_error("this scene isn't recording its undo history");
    r.flush();
    const std::string root = path.starts_with('|') ? path : "|" + path;
    for (size_t i = r.entries.size(); entry == SIZE_MAX && i-- > 0;)
        if (const Key k = r.docKey(r.entries[i].state))
            if (const json outline = getOutline(k, r.store); nodesByKey(outline).contains(root))
                entry = i;
    if (entry >= r.entries.size())
        throw std::runtime_error("the recording has no object at " + root);

    const json doc = r.doc(r.entries[entry].state);
    const NodesByKey by = nodesByKey(doc);
    const Sources sources = sourcesOf(doc);
    if (!by.contains(root))
        throw std::runtime_error(root + " wasn't in the scene at that step");

    Keys here;
    for (NodeId id : g.nodes())
        here.insert(graphKey(g, id));
    Keys want = subtree(by, root);
    want.merge(feeders(by, sources, want));
    // A material the scene still has is used as it is now, since meshes find theirs by name.
    Keys materials = materialsOf(by, want);
    std::erase_if(materials, [&](const std::string& key) { return here.contains(key); });
    want.merge(feeders(by, sources, materials));
    want.merge(materials);

    // Groups it was in come back around it, so it lands where it was. Any other parent that is gone leaves it at the top.
    std::string lost;
    for (std::string up = root.substr(0, root.rfind('|')); lost.empty() && !up.empty() && !here.contains(up); up.resize(up.rfind('|')))
        if (by.at(up)->value("type", "") == "transform")
            want.insert(up);
        else
            lost = up;
    const auto rebase = [&](const std::string& p) {
        return !lost.empty() && (p == lost || p.starts_with(lost + "|")) ? p.substr(lost.size()) : p;
    };

    json part = {{"nodes", json::array()}, {"connections", json::array()}};
    size_t rootAt = 0;
    for (const json& jn : doc["nodes"])
    {
        const std::string key = nodeKey(jn);
        if (!want.contains(key))
            continue;
        json n = jn;
        if (n.contains("parent"))
        {
            if (const std::string parent = rebase(n["parent"].get<std::string>()); parent.empty())
                n.erase("parent");
            else
                n["parent"] = parent;
        }
        if (n.contains("attrs"))
            for (auto& [attr, v] : n["attrs"].items())
                if (hasMeshRef(v))
                    v = getDoc(Key::fromJson(v["$hm"]), r.store);
        if (key == root)
            rootAt = part["nodes"].size();
        part["nodes"].push_back(std::move(n));
    }
    for (const json& c : member(doc, "connections"))
        if (c.is_array() && c.size() == 2)
        {
            const std::string src = c[0].get<std::string>(), dst = c[1].get<std::string>();
            if (want.contains(src.substr(0, src.find('.'))) && want.contains(dst.substr(0, dst.find('.'))))
                part["connections"].push_back(json::array({rebase(src), rebase(dst)}));
        }
    for (const json& n : part["nodes"])
        if (!scene::types::find(n.value("type", "")))
            throw std::runtime_error(n.value("name", "") + " needs an extension that isn't loaded");

    std::vector<std::string> warnings;
    const std::vector<NodeId> created = instantiate(part, "", 0, paths::currentSceneDir(), warnings);
    if (!lost.empty())
        warnings.push_back(lost + " is gone, so " + root + " came back at the top of the scene");
    for (const std::string& w : warnings)
        log::warn("undo history: {}", w);
    g.select({created.at(rootAt)});
    return created[rootAt];
}

void install()
{
    UndoStack::get().addListener(onStackChanged);
    registerUiSection(
        kSection, [] { return rec().choice ? json{{"record", *rec().choice}} : json(); },
        [](const json& j) {
            rec().choice = j.is_object() && j.contains("record") ? std::optional(j.value("record", false)) : std::nullopt;
        });
    events::subscribe(events::Event::SceneOpened, [](const events::EventData&) {
        Recorder& r = rec();
        r.on = false;
        closeStore();
        autoStart(true);
        events::send({.type = events::Event::UndoStackChanged});
    });
    events::subscribe(events::Event::SceneNew, [](const events::EventData&) {
        Recorder& r = rec();
        r.on = false;
        r.choice.reset();
        closeStore();
        // The last scene's setting is gone, so the new scene is clean without it.
        io::markClean();
        autoStart(false);
        events::send({.type = events::Event::UndoStackChanged});
    });
    events::subscribe(events::Event::SceneSaved, [](const events::EventData& e) {
        try
        {
            onSaved(e.path);
        }
        catch (const std::exception& ex)
        {
            log::warn("undo history: {}", ex.what());
        }
    });
    events::subscribe(events::Event::Shutdown, [](const events::EventData&) {
        Recorder& r = rec();
        r.on = false;
        closeStore();
        r.stopWorker();
    });
}

void registerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "undoHistoryRecord",
        .doc = "Record the open scene's undo history: every state an undo step leaves, saved with the scene into its history file, so "
               "the steps come back when it opens again and renderTimelapse can replay the work. Kept with the scene. Returns "
               "{recording, path}.",
        .flags = {{"on", "", T::Bool, true, "False stops recording. The file stays until undoHistoryDelete."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            try
            {
                setRecording(a.get<bool>("on", true));
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("undoHistoryRecord: ") + e.what());
            }
            return {{"recording", recording()}, {"path", storePath().string()}};
        },
    });
    ops::registerCommand({
        .name = "undoHistoryInfo",
        .doc = "The open scene's recorded undo history: {recording, path, bytes, states, entries, progression} (progression is "
               "how many states a timelapse shows without undone work).",
        .undoable = false,
        .run = [](const Args&) -> json {
            Recorder& r = rec();
            json timelineJson = json::array();
            for (const Entry& e : r.entries)
                timelineJson.push_back({{"state", e.state}, {"kind", kindName(e.kind)}, {"time", e.time}, {"label", e.label}});
            return {{"recording", r.on},
                    {"path", storePath().string()},
                    {"bytes", storeBytes()},
                    {"states", r.on ? r.stateCount() : 0},
                    {"entries", std::move(timelineJson)},
                    {"progression", r.on ? progression(false).size() : 0}};
        },
    });
    ops::registerCommand({
        .name = "undoHistoryObjects",
        .doc = "Objects the recorded undo history holds that the scene no longer has, newest first: [{path, type, missing, versions: "
               "[{entry, time, label}]}]. entry is for undoHistoryBringBack.",
        .flags = {{"all", "", T::Bool, false, "List the scene's own top-level objects too, for going back to an earlier version of one."}},
        .undoable = false,
        .run = [](const Args& a) -> json {
            json out = json::array();
            for (const RecordedObject& o : recordedObjects(a.get<bool>("all", false)))
            {
                json versions = json::array();
                for (const ObjectVersion& v : o.versions)
                    versions.push_back({{"entry", v.entry}, {"time", v.time}, {"label", v.label}});
                out.push_back({{"path", o.path}, {"type", o.type}, {"missing", o.missing}, {"versions", std::move(versions)}});
            }
            return out;
        },
    });
    ops::registerCommand({
        .name = "undoHistoryBringBack",
        .doc = "Copy an object out of the recorded undo history into the scene as it is now, with its children, generators and any of "
               "its materials the scene lacks. An object still in the scene stays, and the copy gets a name of its own. Returns the copy.",
        .positionalDoc = "path",
        .flags = {{"entry", "e", T::Int, nullptr, "The step to take it from, from undoHistoryObjects. Default is the newest that has it.", {}, {}, 0.0}},
        .undoable = false, // it opens a step of its own, named for the panel
        .run = [](const Args& a) -> json {
            if (a.positional.empty() || !a.positional[0].is_string())
                throw CommandError("undoHistoryBringBack: name the object, as undoHistoryObjects lists it");
            try
            {
                UndoChunk chunk("Bring Back");
                const NodeId id = bringBackObject(a.positional[0].get<std::string>(), a.has("entry") ? a.get<size_t>("entry") : SIZE_MAX);
                return Graph::current().node(id)->path();
            }
            catch (const std::runtime_error& e)
            {
                throw CommandError(std::string("undoHistoryBringBack: ") + e.what());
            }
        },
    });
    ops::registerCommand({
        .name = "undoHistoryDelete",
        .doc = "Stop recording the open scene's undo history and delete its history file.",
        .undoable = false,
        .run = [](const Args&) -> json {
            deleteHistory();
            return nullptr;
        },
    });
}
} // namespace lila::io::undoRecord
