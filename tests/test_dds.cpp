#include <doctest/doctest.h>

#include "core/Dds.h"
#include "core/ImageIO.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <tuple>

namespace fs = std::filesystem;
using namespace lila;

namespace
{
/** A legacy-header DDS of one fourCC format, its levels' blocks given whole. */
fs::path writeDds(const char* name, const char fourCC[4], int w, int h, int mips, const std::vector<uint8_t>& texels)
{
    std::vector<uint8_t> b(128, 0);
    auto put = [&](size_t at, uint32_t v) { std::memcpy(&b[at], &v, 4); };
    std::memcpy(b.data(), "DDS ", 4);
    put(4, 124);
    put(8, 0x1007 | (mips > 1 ? 0x20000 : 0));
    put(12, uint32_t(h));
    put(16, uint32_t(w));
    put(28, uint32_t(mips));
    put(76, 32);
    put(80, 0x4);
    std::memcpy(&b[84], fourCC, 4);
    b.insert(b.end(), texels.begin(), texels.end());
    const fs::path p = fs::temp_directory_path() / name;
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
    return p;
}

/** A BC1 block of one colour: both endpoints the RGB565 value, every index 0. */
std::vector<uint8_t> bc1Block(uint16_t rgb565)
{
    return {uint8_t(rgb565), uint8_t(rgb565 >> 8), uint8_t(rgb565), uint8_t(rgb565 >> 8), 0, 0, 0, 0};
}
} // namespace

TEST_CASE("dds: BC1 with mips reads its levels and decodes to its colour")
{
    std::vector<uint8_t> texels;
    for (int i = 0; i < 4 + 1 + 1; ++i) // 8x8, 4x4, 2x2: blocks round up
    {
        const std::vector<uint8_t> red = bc1Block(0xF800);
        texels.insert(texels.end(), red.begin(), red.end());
    }
    const fs::path p = writeDds("lila_test_bc1.dds", "DXT1", 8, 8, 3, texels);
    dds::File f;
    std::string err;
    REQUIRE(dds::read(p, f, &err));
    CHECK(f.format == dds::Format::BC1);
    REQUIRE(f.levels.size() == 3);
    CHECK(f.levels[1].width == 4);
    CHECK(f.levels[2].size == 8);
    const std::vector<float> rgba = dds::decodeFloat(f, 0);
    REQUIRE(rgba.size() == 8 * 8 * 4);
    CHECK(rgba[0] == doctest::Approx(1.0f));
    CHECK(rgba[1] == doctest::Approx(0.0f));
    CHECK(rgba[3] == doctest::Approx(1.0f));

    const image::Image img = image::read(p);
    CHECK(img.width == 8);
    CHECK(img.rgba.size() == 8 * 8 * 4);
    fs::remove(p);
}

TEST_CASE("dds: BC5 decodes as a normal map with Z rebuilt")
{
    // Both channels flat at 128: X and Y near 0, so Z is near 1.
    const std::vector<uint8_t> block = {128, 128, 0, 0, 0, 0, 0, 0, 128, 128, 0, 0, 0, 0, 0, 0};
    const fs::path p = writeDds("lila_test_bc5.dds", "ATI2", 4, 4, 1, block);
    dds::File f;
    REQUIRE(dds::read(p, f));
    CHECK(f.format == dds::Format::BC5);
    const std::vector<uint8_t> rgba = dds::decodeRgba8(f.format, 4, 4, f.data.data());
    CHECK(rgba[0] == 128);
    CHECK(rgba[1] == 128);
    CHECK(rgba[2] >= 254);
    fs::remove(p);
}

TEST_CASE("dds: truncated and unsupported files fail with a reason")
{
    const fs::path p = writeDds("lila_test_short.dds", "DXT1", 64, 64, 1, {1, 2, 3});
    dds::File f;
    std::string err;
    CHECK_FALSE(dds::read(p, f, &err));
    CHECK_FALSE(err.empty());
    const fs::path q = writeDds("lila_test_odd.dds", "XYZW", 4, 4, 1, bc1Block(0));
    CHECK_FALSE(dds::read(q, f, &err));
    CHECK(err.find("unsupported") != std::string::npos);
    fs::remove(p);
    fs::remove(q);
}

namespace
{
/** A smooth RGBA gradient, w by h. */
std::vector<uint8_t> gradient(int w, int h)
{
    std::vector<uint8_t> rgba(size_t(w) * size_t(h) * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            uint8_t* p = &rgba[(size_t(y) * size_t(w) + size_t(x)) * 4];
            p[0] = uint8_t(x * 255 / std::max(1, w - 1));
            p[1] = uint8_t(y * 255 / std::max(1, h - 1));
            p[2] = 96;
            p[3] = 255;
        }
    return rgba;
}

int maxError(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int channels)
{
    int worst = 0;
    for (size_t i = 0; i < a.size(); ++i)
        if (int(i % 4) < channels)
            worst = std::max(worst, std::abs(int(a[i]) - int(b[i])));
    return worst;
}
} // namespace

TEST_CASE("dds: compress builds a full chain each format decodes close to its source")
{
    const std::vector<uint8_t> src = gradient(64, 32);
    for (auto [format, channels, limit] : {std::tuple{dds::Format::BC7, 3, 12}, {dds::Format::BC1, 3, 20}, {dds::Format::BC4, 1, 8}, {dds::Format::BC5, 2, 8}})
    {
        CAPTURE(int(format));
        const dds::File f = dds::compress(format, 64, 32, src, false, false);
        REQUIRE(f.levels.size() == 7); // 64x32 down to 1x1
        CHECK(f.levels.back().width == 1);
        CHECK(f.levels.back().height == 1);
        const std::vector<uint8_t> back = dds::decodeRgba8(format, 64, 32, f.data.data());
        CHECK(maxError(src, back, channels) <= limit);
    }
}

TEST_CASE("dds: a written chain reads back whole, and from a later level on")
{
    const dds::File f = dds::compress(dds::Format::BC7, 128, 128, gradient(128, 128), true, false);
    const fs::path p = fs::temp_directory_path() / "lila_test_chain.dds";
    REQUIRE(dds::write(p, f));
    dds::File whole;
    REQUIRE(dds::read(p, whole));
    CHECK(whole.format == dds::Format::BC7);
    CHECK(whole.srgb);
    CHECK(whole.levels.size() == f.levels.size());
    CHECK(whole.data == f.data);

    dds::File tail;
    REQUIRE(dds::readLevels(p, tail, 3));
    CHECK(tail.width == 128);
    REQUIRE(tail.levels.size() == f.levels.size() - 3);
    CHECK(tail.levels.front().width == 16);
    CHECK(tail.levels.front().offset == 0);
    CHECK(std::equal(tail.data.begin(), tail.data.end(), f.data.begin() + std::ptrdiff_t(f.levels[3].offset)));
    fs::remove(p);
}

TEST_CASE("dds: half float chains keep their values and average down")
{
    std::vector<float> rgba(4 * 4 * 4, 0.0f);
    for (size_t i = 0; i < rgba.size(); i += 4)
        rgba[i] = (i / 4) % 2 ? 3.0f : 1.0f, rgba[i + 3] = 1.0f;
    const dds::File f = dds::halfChain(4, 4, rgba);
    REQUIRE(f.levels.size() == 3);
    const fs::path p = fs::temp_directory_path() / "lila_test_half.dds";
    REQUIRE(dds::write(p, f));
    dds::File back;
    REQUIRE(dds::read(p, back));
    CHECK(back.format == dds::Format::RGBA16F);
    const std::vector<float> top = dds::decodeFloat(back, 0);
    CHECK(top[0] == doctest::Approx(1.0f));
    CHECK(top[4] == doctest::Approx(3.0f));
    const std::vector<float> one = dds::decodeFloat(back, 2);
    CHECK(one[0] == doctest::Approx(2.0f));
    fs::remove(p);
}
