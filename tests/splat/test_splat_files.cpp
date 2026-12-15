#include "splat/SplatData.h"

#include <doctest/doctest.h>
#include <zlib.h>
#include <zstd.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <glm/gtx/component_wise.hpp>
#include <random>

using namespace lila::splat;
namespace fs = std::filesystem;

namespace
{
fs::path temp(const char* name)
{
    const fs::path dir = fs::temp_directory_path() / "lila_splat_tests";
    fs::create_directories(dir);
    return dir / name;
}

SplatSet randomSet(size_t n, int degree, unsigned seed = 3)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> u(-1.0f, 1.0f), pos01(0.0f, 1.0f);
    SplatSet s;
    s.shDegree = degree;
    s.resize(n);
    for (size_t i = 0; i < n; ++i)
    {
        s.position[i] = glm::vec3(u(rng), u(rng), u(rng)) * 3.0f;
        s.scale[i] = glm::exp(glm::vec3(u(rng), u(rng), u(rng)) * 2.0f - 4.0f);
        s.rotation[i] = glm::normalize(glm::quat(u(rng), u(rng), u(rng), u(rng)));
        s.opacity[i] = 0.05f + 0.9f * pos01(rng);
        s.color[i] = glm::vec3(pos01(rng), pos01(rng), pos01(rng));
    }
    for (float& v : s.sh)
        v = u(rng) * 0.5f;
    return s;
}

/** Same rotation either sign. */
float rotationError(const glm::quat& a, const glm::quat& b)
{
    return 1.0f - std::abs(glm::dot(a, b));
}

void write(const fs::path& p, const std::vector<uint8_t>& bytes)
{
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

uint8_t q8(float v)
{
    return uint8_t(std::clamp(std::lround(v), 0l, 255l));
}

/** The attribute streams of an SPZ (positions, alphas, colours, scales, rotations, SH), as Niantic's packer writes them. */
std::vector<std::vector<uint8_t>> spzStreams(const SplatSet& s, bool smallestThree)
{
    std::vector<std::vector<uint8_t>> out(6);
    for (size_t i = 0; i < s.size(); ++i)
        for (int c = 0; c < 3; ++c)
        {
            const int32_t v = int32_t(std::lround(s.position[i][c] * 4096.0f));
            for (int k = 0; k < 3; ++k)
                out[0].push_back(uint8_t((v >> (8 * k)) & 0xff));
        }
    for (size_t i = 0; i < s.size(); ++i)
        out[1].push_back(q8(s.opacity[i] * 255.0f));
    for (size_t i = 0; i < s.size(); ++i)
        for (int c = 0; c < 3; ++c)
            out[2].push_back(q8(((s.color[i][c] - 0.5f) / kShC0 * 0.15f + 0.5f) * 255.0f));
    for (size_t i = 0; i < s.size(); ++i)
        for (int c = 0; c < 3; ++c)
            out[3].push_back(q8((std::log(s.scale[i][c]) + 10.0f) * 16.0f));
    for (size_t i = 0; i < s.size(); ++i)
    {
        glm::quat q = s.rotation[i];
        const float xyzw[4] = {q.x, q.y, q.z, q.w};
        if (smallestThree)
        {
            int largest = 0;
            for (int k = 1; k < 4; ++k)
                if (std::abs(xyzw[k]) > std::abs(xyzw[largest]))
                    largest = k;
            const float sign = xyzw[largest] < 0 ? -1.0f : 1.0f;
            uint32_t comp = uint32_t(largest);
            for (int k = 0; k < 4; ++k)
                if (k != largest)
                {
                    const float v = xyzw[k] * sign;
                    const uint32_t mag = uint32_t(std::lround(511.0f * std::abs(v) / 0.70710678f));
                    comp = (comp << 10) | ((v < 0 ? 1u : 0u) << 9) | mag;
                }
            for (int k = 0; k < 4; ++k)
                out[4].push_back(uint8_t((comp >> (8 * k)) & 0xff));
        }
        else
        {
            const float sign = q.w < 0 ? -1.0f : 1.0f;
            for (int k = 0; k < 3; ++k)
                out[4].push_back(q8((xyzw[k] * sign + 1.0f) * 127.5f));
        }
    }
    for (float v : s.sh)
        out[5].push_back(q8(v * 128.0f + 128.0f));
    return out;
}

void checkClose(const SplatSet& a, const SplatSet& b, float posTol, float colorTol, float scaleTol, float rotTol, float shTol)
{
    REQUIRE(a.size() == b.size());
    REQUIRE(a.shDegree == b.shDegree);
    for (size_t i = 0; i < a.size(); ++i)
    {
        CHECK(glm::length(a.position[i] - b.position[i]) <= posTol);
        CHECK(glm::length(a.color[i] - b.color[i]) <= colorTol);
        CHECK(std::abs(a.opacity[i] - b.opacity[i]) <= colorTol);
        CHECK(glm::length(glm::log(a.scale[i]) - glm::log(b.scale[i])) <= scaleTol);
        CHECK(rotationError(a.rotation[i], b.rotation[i]) <= rotTol);
    }
    for (size_t k = 0; k < a.sh.size(); ++k)
        CHECK(std::abs(a.sh[k] - b.sh[k]) <= shTol);
}
} // namespace

TEST_CASE("splat files: 3DGS PLY round trip keeps every value")
{
    const SplatSet s = randomSet(1000, 3);
    const fs::path p = temp("roundtrip.ply");
    writePly(p, s);
    CHECK(isSplatPly(p));
    CHECK(readable(p));
    const SplatSet r = readSplats(p);
    CHECK(r.format == "3DGS PLY");
    CHECK(r.frame == Frame::YDown);
    checkClose(s, r, 1e-6f, 1e-5f, 1e-5f, 1e-6f, 0.0f);
    // A lower SH degree keeps the lower coefficients.
    const SplatSet r1 = readSplats(p, 1);
    REQUIRE(r1.shDegree == 1);
    for (size_t i = 0; i < s.size(); ++i)
        for (int k = 0; k < 9; ++k)
            CHECK(r1.sh[i * 9 + size_t(k)] == s.sh[i * 45 + size_t(k)]);
}

TEST_CASE("splat files: a mesh PLY is not a splat")
{
    const fs::path p = temp("mesh.ply");
    std::ofstream out(p, std::ios::binary);
    out << "ply\nformat ascii 1.0\nelement vertex 3\nproperty float x\nproperty float y\nproperty float z\nelement face 1\n"
           "property list uchar int vertex_indices\nend_header\n0 0 0\n1 0 0\n0 1 0\n3 0 1 2\n";
    out.close();
    CHECK_FALSE(isSplatPly(p));
    CHECK_FALSE(readable(p));
}

TEST_CASE("splat files: .splat")
{
    const SplatSet s = randomSet(500, 0);
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i < s.size(); ++i)
    {
        const float f[6] = {s.position[i].x, s.position[i].y, s.position[i].z, s.scale[i].x, s.scale[i].y, s.scale[i].z};
        const uint8_t* fb = reinterpret_cast<const uint8_t*>(f);
        bytes.insert(bytes.end(), fb, fb + 24);
        for (int c = 0; c < 3; ++c)
            bytes.push_back(q8(s.color[i][c] * 255.0f));
        bytes.push_back(q8(s.opacity[i] * 255.0f));
        const glm::quat q = s.rotation[i];
        for (float v : {q.w, q.x, q.y, q.z})
            bytes.push_back(q8(v * 128.0f + 128.0f));
    }
    const fs::path p = temp("test.splat");
    write(p, bytes);
    const SplatSet r = readSplats(p);
    CHECK(r.format == "splat");
    checkClose(s, r, 1e-6f, 0.01f, 1e-5f, 1e-3f, 0.0f);
}

TEST_CASE("splat files: SPZ v2 (gzip) and v4 (zstd streams)")
{
    const SplatSet s = randomSet(800, 2);
    SUBCASE("v2")
    {
        std::vector<uint8_t> raw(16, 0);
        const uint32_t head[3] = {0x5053474e, 2, uint32_t(s.size())};
        std::memcpy(raw.data(), head, 12);
        raw[12] = uint8_t(s.shDegree);
        raw[13] = 12;
        for (const std::vector<uint8_t>& st : spzStreams(s, false))
            raw.insert(raw.end(), st.begin(), st.end());
        std::vector<uint8_t> gz(compressBound(uLong(raw.size())) + 64);
        z_stream z{};
        deflateInit2(&z, 6, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
        z.next_in = raw.data();
        z.avail_in = uInt(raw.size());
        z.next_out = gz.data();
        z.avail_out = uInt(gz.size());
        REQUIRE(deflate(&z, Z_FINISH) == Z_STREAM_END);
        gz.resize(z.total_out);
        deflateEnd(&z);
        const fs::path p = temp("v2.spz");
        write(p, gz);
        const SplatSet r = readSplats(p);
        CHECK(r.format == "SPZ v2");
        CHECK(r.frame == Frame::YUp);
        checkClose(s, r, 1.0f / 4096.0f, 0.02f, 0.06f, 4e-3f, 1.0f / 128.0f);
    }
    SUBCASE("v4")
    {
        const std::vector<std::vector<uint8_t>> streams = spzStreams(s, true);
        std::vector<uint8_t> file(32, 0);
        const uint32_t head[3] = {0x5053474e, 4, uint32_t(s.size())};
        std::memcpy(file.data(), head, 12);
        file[12] = uint8_t(s.shDegree);
        file[13] = 12;
        file[15] = 6;
        const uint32_t toc = 32;
        std::memcpy(file.data() + 16, &toc, 4);
        std::vector<std::vector<uint8_t>> packed;
        for (const std::vector<uint8_t>& st : streams)
        {
            std::vector<uint8_t> c(ZSTD_compressBound(st.size()));
            c.resize(ZSTD_compress(c.data(), c.size(), st.data(), st.size(), 3));
            const uint64_t sizes[2] = {c.size(), st.size()};
            const uint8_t* sb = reinterpret_cast<const uint8_t*>(sizes);
            file.insert(file.end(), sb, sb + 16);
            packed.push_back(std::move(c));
        }
        for (const std::vector<uint8_t>& c : packed)
            file.insert(file.end(), c.begin(), c.end());
        const fs::path p = temp("v4.spz");
        write(p, file);
        const SplatSet r = readSplats(p);
        CHECK(r.format == "SPZ v4");
        checkClose(s, r, 1.0f / 4096.0f, 0.02f, 0.06f, 1e-5f, 1.0f / 128.0f);
    }
}

TEST_CASE("splat files: real captures agree across formats" * doctest::skip(std::getenv("LILA_SPLAT_SAMPLES") == nullptr))
{
    // The same capture as SuperSplat writes it compressed and as SPZ: same splats, the SPZ in Y-up axes.
    const fs::path dir = std::getenv("LILA_SPLAT_SAMPLES");
    const SplatSet ply = readSplats(dir / "biker.compressed.ply");
    const SplatSet spz = readSplats(dir / "biker.spz");
    MESSAGE(ply.format, " ", ply.size(), " / ", spz.format, " ", spz.size());
    REQUIRE(ply.size() == spz.size());
    double worst = 0.0, sum = 0.0;
    float worstColor = 0.0f;
    for (size_t i = 0; i < ply.size(); ++i)
    {
        const glm::vec3 a = ply.position[i], b(spz.position[i].x, -spz.position[i].y, -spz.position[i].z);
        const double d = glm::length(a - b);
        worst = std::max(worst, d);
        sum += d;
        worstColor = std::max(worstColor, glm::length(ply.color[i] - spz.color[i]));
    }
    MESSAGE("position error worst ", worst, " mean ", sum / double(ply.size()), " colour worst ", worstColor);
    CHECK(sum / double(ply.size()) < 0.01);
}

TEST_CASE("splat files: SOG agrees with the compressed PLY of the same capture" * doctest::skip(std::getenv("LILA_SPLAT_SAMPLES") == nullptr))
{
    const fs::path dir = std::getenv("LILA_SPLAT_SAMPLES");
    const SplatSet sog = readSplats(dir / "skull.sog");
    const SplatSet ply = readSplats(dir / "skull.compressed.ply");
    MESSAGE(sog.format, " ", sog.size(), " / ", ply.format, " ", ply.size());
    REQUIRE(sog.size() == ply.size());
    // Both are written from the same splats, but not necessarily in the same order: compare nearest centres.
    glm::vec3 lo(1e30f), hi(-1e30f);
    for (const glm::vec3& p : ply.position)
        lo = glm::min(lo, p), hi = glm::max(hi, p);
    const float extent = glm::compMax(hi - lo);
    double sum = 0.0;
    size_t checked = 0;
    for (size_t i = 0; i < sog.size(); i += sog.size() / 200)
    {
        float best = 1e30f;
        size_t bestJ = 0;
        for (size_t j = 0; j < ply.size(); ++j)
            if (const float d = glm::length(ply.position[j] - sog.position[i]); d < best)
                best = d, bestJ = j;
        sum += best;
        ++checked;
        CHECK(best < extent * 0.01f);
        CHECK(glm::length(ply.color[bestJ] - sog.color[i]) < 0.15f);
        CHECK(std::abs(ply.opacity[bestJ] - sog.opacity[i]) < 0.05f);
        CHECK(glm::length(glm::log(ply.scale[bestJ]) - glm::log(sog.scale[i])) < 0.3f);
        CHECK(rotationError(ply.rotation[bestJ], sog.rotation[i]) < 0.01f);
    }
    MESSAGE("mean nearest distance ", sum / double(checked), " of extent ", extent);
}
