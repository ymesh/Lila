#include "splat/SplatData.h"

#include "core/ImageIO.h"
#include "core/Profile.h"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>
#include <nlohmann/json.hpp>

#include <glm/gtc/packing.hpp>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <stdexcept>

namespace lila::splat
{
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace
{
float sigmoid(float x)
{
    return 1.0f / (1.0f + std::exp(-x));
}

float logit(float p)
{
    p = std::clamp(p, 1e-6f, 1.0f - 1e-6f);
    return std::log(p / (1.0f - p));
}

std::string lower(std::string s)
{
    for (char& c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::vector<uint8_t> readAll(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("can't open " + path.string());
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    in.seekg(0);
    std::vector<uint8_t> bytes(size_t(std::max<std::streamoff>(size, 0)));
    in.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size()));
    if (!in)
        throw std::runtime_error("can't read " + path.string());
    return bytes;
}

// ---------------------------------------------------------------------------------------------------------------- PLY

struct PlyProperty
{
    std::string name;
    std::string type; // float, double, uchar, uint, ...
    size_t offset = 0;
    size_t size = 0;
};

struct PlyElement
{
    std::string name;
    size_t count = 0;
    std::vector<PlyProperty> props;
    size_t stride = 0;
    size_t offset = 0; // of its first record in the body

    const PlyProperty* find(std::string_view n) const
    {
        for (const PlyProperty& p : props)
            if (p.name == n)
                return &p;
        return nullptr;
    }
};

size_t typeSize(const std::string& t)
{
    if (t == "char" || t == "uchar" || t == "int8" || t == "uint8")
        return 1;
    if (t == "short" || t == "ushort" || t == "int16" || t == "uint16")
        return 2;
    if (t == "int" || t == "uint" || t == "float" || t == "int32" || t == "uint32" || t == "float32")
        return 4;
    if (t == "double" || t == "float64")
        return 8;
    throw std::runtime_error("PLY property type " + t + " is not supported");
}

struct PlyHeader
{
    std::vector<PlyElement> elements;
    size_t bodyOffset = 0;
    bool binaryLE = false;

    const PlyElement* find(std::string_view n) const
    {
        for (const PlyElement& e : elements)
            if (e.name == n)
                return &e;
        return nullptr;
    }
};

/** The header of a PLY, from the start of its bytes (or of a prefix of them). Throws on anything but binary little endian. */
PlyHeader parseHeader(const uint8_t* data, size_t size)
{
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    const size_t end = text.find("end_header");
    if (text.substr(0, 3) != "ply" || end == std::string_view::npos)
        throw std::runtime_error("not a PLY file");
    size_t body = text.find('\n', end);
    if (body == std::string_view::npos)
        throw std::runtime_error("PLY header has no end");
    PlyHeader h;
    h.bodyOffset = body + 1;
    std::istringstream lines{std::string(text.substr(0, end))};
    for (std::string line; std::getline(lines, line);)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::istringstream words(line);
        std::string word;
        words >> word;
        if (word == "format")
        {
            std::string kind;
            words >> kind;
            h.binaryLE = kind == "binary_little_endian";
            if (!h.binaryLE)
                throw std::runtime_error("PLY splats must be binary little endian, this one is " + kind);
        }
        else if (word == "element")
        {
            PlyElement e;
            words >> e.name >> e.count;
            h.elements.push_back(std::move(e));
        }
        else if (word == "property" && !h.elements.empty())
        {
            PlyProperty p;
            words >> p.type;
            if (p.type == "list")
                throw std::runtime_error("PLY list properties are not splat data");
            words >> p.name;
            p.size = typeSize(p.type);
            PlyElement& e = h.elements.back();
            p.offset = e.stride;
            e.stride += p.size;
            e.props.push_back(std::move(p));
        }
    }
    size_t at = 0;
    for (PlyElement& e : h.elements)
    {
        e.offset = at;
        at += e.stride * e.count;
    }
    return h;
}

double readValue(const uint8_t* p, const std::string& t)
{
    if (t == "float" || t == "float32")
        return std::bit_cast<float>(*reinterpret_cast<const uint32_t*>(p));
    if (t == "double" || t == "float64")
    {
        double d;
        std::memcpy(&d, p, 8);
        return d;
    }
    if (t == "uchar" || t == "uint8")
        return *p;
    if (t == "char" || t == "int8")
        return *reinterpret_cast<const int8_t*>(p);
    if (t == "ushort" || t == "uint16")
    {
        uint16_t v;
        std::memcpy(&v, p, 2);
        return v;
    }
    if (t == "short" || t == "int16")
    {
        int16_t v;
        std::memcpy(&v, p, 2);
        return v;
    }
    if (t == "uint" || t == "uint32")
    {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    }
    int32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

uint32_t readU32(const uint8_t* p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

/** Reads one property of every record of an element as floats; zeros when the element lacks it. */
struct Column
{
    const uint8_t* base = nullptr;
    const PlyProperty* prop = nullptr;
    size_t stride = 0;
    bool fast = false;
    float operator[](size_t i) const
    {
        if (!prop)
            return 0.0f;
        const uint8_t* p = base + i * stride + prop->offset;
        if (fast)
            return std::bit_cast<float>(readU32(p));
        return float(readValue(p, prop->type));
    }
    explicit operator bool() const { return prop != nullptr; }
};

Column column(const uint8_t* body, const PlyElement& e, std::string_view name)
{
    Column c;
    c.base = body + e.offset;
    c.prop = e.find(name);
    c.stride = e.stride;
    c.fast = c.prop && (c.prop->type == "float" || c.prop->type == "float32");
    return c;
}

/** The set with its SH cut to degree (lower coefficients kept). */
SplatSet truncateSh(SplatSet s, int degree)
{
    degree = std::clamp(degree, 0, s.shDegree);
    const size_t from = size_t(shRestCount(s.shDegree)) * 3, to = size_t(shRestCount(degree)) * 3;
    std::vector<float> sh(s.size() * to);
    for (size_t i = 0; i < s.size(); ++i)
        std::copy_n(s.sh.begin() + std::ptrdiff_t(i * from), to, sh.begin() + std::ptrdiff_t(i * to));
    s.sh = std::move(sh);
    s.shDegree = degree;
    return s;
}

/** A standard 3DGS PLY body, read from in (at the body's start) a block of records at a time. */
SplatSet readStandardPly(std::istream& in, const PlyElement& v, int maxDegree)
{
    SplatSet s;
    s.format = "3DGS PLY";
    s.frame = Frame::YDown;
    const size_t n = v.count;
    int rest = 0;
    while (v.find("f_rest_" + std::to_string(rest)))
        ++rest;
    const int fileDegree = rest >= 45 ? 3 : rest >= 24 ? 2 : rest >= 9 ? 1 : 0;
    s.shDegree = std::min(fileDegree, std::max(maxDegree, 0));
    const int coeffs = shRestCount(s.shDegree);
    s.resize(n);
    constexpr size_t kBlock = 65536;
    std::vector<uint8_t> block(kBlock * v.stride);
    PlyElement local = v;
    local.offset = 0;
    const uint8_t* body = block.data();
    const Column x = column(body, local, "x"), y = column(body, local, "y"), z = column(body, local, "z");
    const Column dc[3] = {column(body, local, "f_dc_0"), column(body, local, "f_dc_1"), column(body, local, "f_dc_2")};
    const Column op = column(body, local, "opacity");
    const Column sc[3] = {column(body, local, "scale_0"), column(body, local, "scale_1"), column(body, local, "scale_2")};
    const Column rot[4] = {column(body, local, "rot_0"), column(body, local, "rot_1"), column(body, local, "rot_2"), column(body, local, "rot_3")};
    // Some exporters write plain colour instead of SH.
    const Column rgb[3] = {column(body, local, "red"), column(body, local, "green"), column(body, local, "blue")};
    if (!x || !sc[0] || !rot[0])
        throw std::runtime_error("PLY has no Gaussian splat properties (x, scale_0, rot_0)");
    // f_rest is channel-major in the file: all of red's coefficients, then green's, then blue's.
    const int fileCoeffs = rest / 3;
    std::vector<Column> restCols;
    for (int k = 0; k < rest; ++k)
        restCols.push_back(column(body, local, "f_rest_" + std::to_string(k)));
    for (size_t first = 0; first < n; first += kBlock)
    {
        const size_t count = std::min(kBlock, n - first);
        in.read(reinterpret_cast<char*>(block.data()), std::streamsize(count * v.stride));
        if (size_t(in.gcount()) != count * v.stride)
            throw std::runtime_error("PLY is cut short at splat " + std::to_string(first + size_t(in.gcount()) / v.stride) + " of " + std::to_string(n));
        for (size_t j = 0; j < count; ++j)
        {
            const size_t i = first + j;
            s.position[i] = {x[j], y[j], z[j]};
            if (dc[0])
                s.color[i] = glm::vec3(0.5f) + kShC0 * glm::vec3(dc[0][j], dc[1][j], dc[2][j]);
            else if (rgb[0])
                s.color[i] = glm::vec3(rgb[0][j], rgb[1][j], rgb[2][j]) / 255.0f;
            else
                s.color[i] = glm::vec3(0.8f);
            s.opacity[i] = op ? sigmoid(op[j]) : 1.0f;
            s.scale[i] = glm::exp(glm::vec3(sc[0][j], sc[1][j], sc[2][j]));
            glm::quat q(rot[0][j], rot[1][j], rot[2][j], rot[3][j]); // file order w, x, y, z
            const float len = glm::length(q);
            s.rotation[i] = len > 0.0f ? q / len : glm::quat(1, 0, 0, 0);
            float* out = s.sh.data() + i * size_t(coeffs) * 3;
            for (int k = 0; k < coeffs; ++k)
                for (int c = 0; c < 3; ++c)
                    out[k * 3 + c] = restCols[size_t(c * fileCoeffs + k)][j];
        }
    }
    return s;
}

float unpackUnorm(uint32_t v, int bits)
{
    const uint32_t t = (1u << bits) - 1u;
    return float(v & t) / float(t);
}

glm::vec3 unpack111011(uint32_t v)
{
    return {unpackUnorm(v >> 21, 11), unpackUnorm(v >> 11, 10), unpackUnorm(v, 11)};
}

glm::vec4 unpack8888(uint32_t v)
{
    return {unpackUnorm(v >> 24, 8), unpackUnorm(v >> 16, 8), unpackUnorm(v >> 8, 8), unpackUnorm(v, 8)};
}

/** SuperSplat's smallest-three rotation: two bits name the largest component, then three 10-bit ones, in w, x, y, z order. */
glm::quat unpackRotation(uint32_t v)
{
    const float norm = 1.0f / (std::sqrt(2.0f) * 0.5f);
    const float a = (unpackUnorm(v >> 20, 10) - 0.5f) * norm;
    const float b = (unpackUnorm(v >> 10, 10) - 0.5f) * norm;
    const float c = (unpackUnorm(v, 10) - 0.5f) * norm;
    const float m = std::sqrt(std::max(0.0f, 1.0f - (a * a + b * b + c * c)));
    float q[4];
    switch (v >> 30)
    {
    case 0: q[0] = m, q[1] = a, q[2] = b, q[3] = c; break;
    case 1: q[0] = a, q[1] = m, q[2] = b, q[3] = c; break;
    case 2: q[0] = a, q[1] = b, q[2] = m, q[3] = c; break;
    default: q[0] = a, q[1] = b, q[2] = c, q[3] = m; break;
    }
    return glm::normalize(glm::quat(q[0], q[1], q[2], q[3]));
}

SplatSet readCompressedPly(const uint8_t* body, const PlyHeader& h)
{
    const PlyElement* chunk = h.find("chunk");
    const PlyElement* v = h.find("vertex");
    if (!chunk || !v)
        throw std::runtime_error("compressed PLY needs chunk and vertex elements");
    SplatSet s;
    s.format = "compressed PLY";
    s.frame = Frame::YDown;
    const size_t n = v->count;
    const PlyElement* shEl = h.find("sh");
    int rest = 0;
    if (shEl)
        rest = int(shEl->props.size());
    s.shDegree = rest >= 45 ? 3 : rest >= 24 ? 2 : rest >= 9 ? 1 : 0;
    const int coeffs = shRestCount(s.shDegree);
    s.resize(n);
    auto col = [&](const PlyElement& e, const char* name) { return column(body, e, name); };
    const Column mn[3] = {col(*chunk, "min_x"), col(*chunk, "min_y"), col(*chunk, "min_z")};
    const Column mx[3] = {col(*chunk, "max_x"), col(*chunk, "max_y"), col(*chunk, "max_z")};
    const Column smn[3] = {col(*chunk, "min_scale_x"), col(*chunk, "min_scale_y"), col(*chunk, "min_scale_z")};
    const Column smx[3] = {col(*chunk, "max_scale_x"), col(*chunk, "max_scale_y"), col(*chunk, "max_scale_z")};
    const Column cmn[3] = {col(*chunk, "min_r"), col(*chunk, "min_g"), col(*chunk, "min_b")};
    const Column cmx[3] = {col(*chunk, "max_r"), col(*chunk, "max_g"), col(*chunk, "max_b")};
    const PlyProperty* pp = v->find("packed_position");
    const PlyProperty* pr = v->find("packed_rotation");
    const PlyProperty* ps = v->find("packed_scale");
    const PlyProperty* pc = v->find("packed_color");
    if (!pp || !pr || !ps || !pc || !mn[0] || !smn[0])
        throw std::runtime_error("compressed PLY is missing packed properties");
    const uint8_t* vb = body + v->offset;
    for (size_t i = 0; i < n; ++i)
    {
        const size_t c = i / 256;
        if (c >= chunk->count)
            throw std::runtime_error("compressed PLY has fewer chunks than its splats need");
        const uint8_t* rec = vb + i * v->stride;
        const glm::vec3 p = unpack111011(readU32(rec + pp->offset));
        const glm::vec3 lo(mn[0][c], mn[1][c], mn[2][c]), hi(mx[0][c], mx[1][c], mx[2][c]);
        s.position[i] = glm::mix(lo, hi, p);
        s.rotation[i] = unpackRotation(readU32(rec + pr->offset));
        const glm::vec3 sp = unpack111011(readU32(rec + ps->offset));
        const glm::vec3 slo(smn[0][c], smn[1][c], smn[2][c]), shi(smx[0][c], smx[1][c], smx[2][c]);
        s.scale[i] = glm::exp(glm::mix(slo, shi, sp));
        const glm::vec4 col4 = unpack8888(readU32(rec + pc->offset));
        glm::vec3 rgb(col4);
        if (cmn[0])
            rgb = glm::mix(glm::vec3(cmn[0][c], cmn[1][c], cmn[2][c]), glm::vec3(cmx[0][c], cmx[1][c], cmx[2][c]), rgb);
        s.color[i] = rgb;
        s.opacity[i] = col4.w;
    }
    if (shEl && coeffs > 0)
    {
        if (shEl->count != n)
            throw std::runtime_error("compressed PLY's sh element does not match its splats");
        const int fileCoeffs = rest / 3;
        const uint8_t* sb = body + shEl->offset;
        for (size_t i = 0; i < n; ++i)
        {
            const uint8_t* rec = sb + i * shEl->stride;
            float* out = s.sh.data() + i * size_t(coeffs) * 3;
            for (int k = 0; k < coeffs; ++k)
                for (int c = 0; c < 3; ++c)
                {
                    const uint8_t b = rec[size_t(c * fileCoeffs + k)];
                    const float t = b == 0 ? 0.0f : b == 255 ? 1.0f : (float(b) + 0.5f) / 256.0f;
                    out[k * 3 + c] = (t - 0.5f) * 8.0f;
                }
        }
    }
    return s;
}

SplatSet readPly(const fs::path& path, int maxDegree)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("can't open " + path.string());
    std::vector<uint8_t> head(65536);
    in.read(reinterpret_cast<char*>(head.data()), std::streamsize(head.size()));
    head.resize(size_t(in.gcount()));
    const PlyHeader h = parseHeader(head.data(), head.size());
    if (h.find("chunk"))
    {
        // Compressed files are a fraction of the size: read whole.
        std::vector<uint8_t> bytes = readAll(path);
        size_t need = h.bodyOffset;
        for (const PlyElement& e : h.elements)
            need += e.stride * e.count;
        if (bytes.size() < need)
            throw std::runtime_error("PLY is cut short: " + std::to_string(bytes.size()) + " bytes of " + std::to_string(need));
        SplatSet s = readCompressedPly(bytes.data() + h.bodyOffset, h);
        if (s.shDegree > maxDegree)
            s = truncateSh(std::move(s), maxDegree);
        return s;
    }
    const PlyElement* v = h.find("vertex");
    if (!v)
        throw std::runtime_error("PLY has no vertex element");
    in.clear();
    in.seekg(std::streamoff(h.bodyOffset + v->offset));
    return readStandardPly(in, *v, maxDegree);
}

// ------------------------------------------------------------------------------------------------------------- .splat

/** antimatter15's .splat: 32 bytes a splat, position and linear scale as floats, RGBA and a w-first rotation as bytes. */
SplatSet readDotSplat(const std::vector<uint8_t>& bytes)
{
    if (bytes.size() % 32 != 0)
        throw std::runtime_error(".splat size is not a multiple of 32 bytes");
    SplatSet s;
    s.format = "splat";
    s.frame = Frame::YDown;
    const size_t n = bytes.size() / 32;
    s.resize(n);
    for (size_t i = 0; i < n; ++i)
    {
        const uint8_t* r = bytes.data() + i * 32;
        float f[6];
        std::memcpy(f, r, sizeof(f));
        s.position[i] = {f[0], f[1], f[2]};
        s.scale[i] = {f[3], f[4], f[5]};
        s.color[i] = glm::vec3(r[24], r[25], r[26]) / 255.0f;
        s.opacity[i] = r[27] / 255.0f;
        const glm::quat q((r[28] - 128) / 128.0f, (r[29] - 128) / 128.0f, (r[30] - 128) / 128.0f, (r[31] - 128) / 128.0f);
        const float len = glm::length(q);
        s.rotation[i] = len > 0.0f ? q / len : glm::quat(1, 0, 0, 0);
    }
    return s;
}

// ---------------------------------------------------------------------------------------------------------------- SPZ

std::vector<uint8_t> gunzip(const std::vector<uint8_t>& in)
{
    z_stream z{};
    if (inflateInit2(&z, 16 + MAX_WBITS) != Z_OK)
        throw std::runtime_error("zlib could not start");
    std::vector<uint8_t> out;
    out.resize(std::max<size_t>(in.size() * 4, 1 << 16));
    z.next_in = const_cast<Bytef*>(in.data());
    z.avail_in = uInt(in.size());
    int r = Z_OK;
    while (r != Z_STREAM_END)
    {
        if (z.total_out >= out.size())
            out.resize(out.size() * 2);
        z.next_out = out.data() + z.total_out;
        z.avail_out = uInt(out.size() - z.total_out);
        r = inflate(&z, Z_NO_FLUSH);
        if (r != Z_OK && r != Z_STREAM_END)
        {
            inflateEnd(&z);
            throw std::runtime_error("SPZ is not a valid gzip stream");
        }
    }
    out.resize(z.total_out);
    inflateEnd(&z);
    return out;
}

/** An SPZ's attributes as the file packs them: per splat 9 position bytes, 1 alpha, 3 colour, 3 scale, 3 or 4 rotation, SH. */
struct SpzStreams
{
    uint32_t version = 0, count = 0;
    int degree = 0, fractional = 12;
    const uint8_t *positions = nullptr, *alphas = nullptr, *colors = nullptr, *scales = nullptr, *rotations = nullptr, *sh = nullptr;
};

SplatSet unpackSpz(const SpzStreams& in)
{
    const uint32_t n = in.count;
    const int coeffs = shRestCount(in.degree);
    const bool halfPositions = in.version == 1;
    const bool smallestThree = in.version >= 3;
    SplatSet s;
    s.format = "SPZ v" + std::to_string(in.version);
    s.frame = Frame::YUp;
    s.shDegree = in.degree;
    s.resize(n);
    const float scale = 1.0f / float(1 << in.fractional);
    const uint8_t* p = in.positions;
    for (uint32_t i = 0; i < n; ++i)
        for (int c = 0; c < 3; ++c)
        {
            if (halfPositions)
            {
                uint16_t h;
                std::memcpy(&h, p, 2);
                p += 2;
                s.position[i][c] = glm::unpackHalf1x16(h);
            }
            else
            {
                int32_t v = int32_t(p[0]) | (int32_t(p[1]) << 8) | (int32_t(p[2]) << 16);
                if (v & 0x800000)
                    v |= int32_t(0xff000000u);
                p += 3;
                s.position[i][c] = float(v) * scale;
            }
        }
    for (uint32_t i = 0; i < n; ++i)
        s.opacity[i] = in.alphas[i] / 255.0f;
    // Colours are SH DC scaled by 0.15 about mid grey.
    for (uint32_t i = 0; i < n; ++i)
        for (int c = 0; c < 3; ++c)
            s.color[i][c] = 0.5f + kShC0 * ((in.colors[i * 3 + c] / 255.0f - 0.5f) / 0.15f);
    for (uint32_t i = 0; i < n; ++i)
        s.scale[i] = glm::exp(glm::vec3(in.scales[i * 3], in.scales[i * 3 + 1], in.scales[i * 3 + 2]) / 16.0f - 10.0f);
    const size_t rotBytes = smallestThree ? 4 : 3;
    for (uint32_t i = 0; i < n; ++i)
    {
        const uint8_t* r = in.rotations + i * rotBytes;
        float xyzw[4];
        if (smallestThree)
        {
            uint32_t comp = readU32(r);
            constexpr uint32_t mask = (1u << 9) - 1u;
            const int largest = int(comp >> 30);
            float sum = 0.0f;
            for (int k = 3; k >= 0; --k)
            {
                if (k == largest)
                    continue;
                const uint32_t mag = comp & mask;
                const bool neg = (comp >> 9) & 1u;
                comp >>= 10;
                xyzw[k] = 0.70710678f * float(mag) / float(mask) * (neg ? -1.0f : 1.0f);
                sum += xyzw[k] * xyzw[k];
            }
            xyzw[largest] = std::sqrt(std::max(0.0f, 1.0f - sum));
        }
        else
        {
            for (int k = 0; k < 3; ++k)
                xyzw[k] = r[k] / 127.5f - 1.0f;
            xyzw[3] = std::sqrt(std::max(0.0f, 1.0f - (xyzw[0] * xyzw[0] + xyzw[1] * xyzw[1] + xyzw[2] * xyzw[2])));
        }
        s.rotation[i] = glm::normalize(glm::quat(xyzw[3], xyzw[0], xyzw[1], xyzw[2]));
    }
    if (in.sh)
        for (size_t k = 0; k < size_t(n) * size_t(coeffs) * 3; ++k)
            s.sh[k] = (float(in.sh[k]) - 128.0f) / 128.0f;
    return s;
}

/**
 * Niantic's .spz. Version 4 and later: a 32-byte header, a table of each attribute stream's sizes, and the streams, each
 * zstd-compressed. Earlier: the whole file gzipped, a 16-byte header, then the attribute streams in the same order.
 */
SplatSet readSpz(const std::vector<uint8_t>& file)
{
    constexpr uint32_t kMagic = 0x5053474e; // "NGSP"
    if (file.size() >= 32 && readU32(file.data()) == kMagic)
    {
        SpzStreams st;
        st.version = readU32(file.data() + 4);
        st.count = readU32(file.data() + 8);
        st.degree = file[12];
        st.fractional = file[13];
        const int streams = file[15];
        const uint32_t toc = readU32(file.data() + 16);
        if (st.version < 4)
            throw std::runtime_error("SPZ version " + std::to_string(st.version) + " without gzip is not valid");
        if (st.degree > 3)
            throw std::runtime_error("SPZ SH degree " + std::to_string(st.degree) + " is not supported");
        const size_t n = st.count, coeffs = size_t(shRestCount(st.degree));
        const size_t expected[6] = {n * 9, n, n * 3, n * 3, n * 4, n * coeffs * 3};
        const int wanted = coeffs ? 6 : 5;
        if (streams != wanted || size_t(toc) + size_t(streams) * 16 > file.size())
            throw std::runtime_error("SPZ table of contents does not match its header");
        std::vector<std::vector<uint8_t>> data(static_cast<size_t>(streams));
        size_t at = toc + size_t(streams) * 16;
        for (int k = 0; k < streams; ++k)
        {
            uint64_t packedSize, size;
            std::memcpy(&packedSize, file.data() + toc + k * 16, 8);
            std::memcpy(&size, file.data() + toc + k * 16 + 8, 8);
            if (size != expected[k] || at + packedSize > file.size())
                throw std::runtime_error("SPZ stream " + std::to_string(k) + " has the wrong size");
            data[size_t(k)].resize(size);
            const size_t got = ZSTD_decompress(data[size_t(k)].data(), size, file.data() + at, size_t(packedSize));
            if (ZSTD_isError(got) || got != size)
                throw std::runtime_error("SPZ stream " + std::to_string(k) + " could not be decompressed");
            at += size_t(packedSize);
        }
        st.positions = data[0].data(), st.alphas = data[1].data(), st.colors = data[2].data();
        st.scales = data[3].data(), st.rotations = data[4].data(), st.sh = coeffs ? data[5].data() : nullptr;
        return unpackSpz(st);
    }
    const std::vector<uint8_t> b = gunzip(file);
    if (b.size() < 16 || readU32(b.data()) != kMagic)
        throw std::runtime_error("not an SPZ file");
    SpzStreams st;
    st.version = readU32(b.data() + 4);
    st.count = readU32(b.data() + 8);
    st.degree = b[12];
    st.fractional = b[13];
    if (st.version < 1 || st.version > 3)
        throw std::runtime_error("SPZ version " + std::to_string(st.version) + " is not supported");
    if (st.degree > 3)
        throw std::runtime_error("SPZ SH degree " + std::to_string(st.degree) + " is not supported");
    const size_t n = st.count, coeffs = size_t(shRestCount(st.degree));
    const size_t posBytes = st.version == 1 ? 6 : 9, rotBytes = st.version >= 3 ? 4 : 3;
    if (b.size() < 16 + n * (posBytes + 1 + 3 + 3 + rotBytes + coeffs * 3))
        throw std::runtime_error("SPZ is cut short");
    const uint8_t* p = b.data() + 16;
    st.positions = p, p += n * posBytes;
    st.alphas = p, p += n;
    st.colors = p, p += n * 3;
    st.scales = p, p += n * 3;
    st.rotations = p, p += n * rotBytes;
    st.sh = coeffs ? p : nullptr;
    return unpackSpz(st);
}

// ---------------------------------------------------------------------------------------------------------------- SOG

/** One SOG texture as bytes, four a texel, texel i holding splat i. */
std::vector<uint8_t> sogTexture(const std::function<std::vector<uint8_t>(const std::string&)>& load, const std::string& name, size_t count)
{
    const std::vector<uint8_t> file = load(name);
    std::string err;
    const image::Image img = image::decodeWebp(file.data(), file.size(), &err);
    if (img.width == 0)
        throw std::runtime_error("SOG texture " + name + ": " + err);
    if (size_t(img.width) * size_t(img.height) < count)
        throw std::runtime_error("SOG texture " + name + " is smaller than its splat count");
    std::vector<uint8_t> out(img.rgba.size());
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = uint8_t(std::lround(img.rgba[i] * 255.0f));
    return out;
}

std::vector<float> floats(const json& j)
{
    std::vector<float> out;
    for (const json& v : j)
        out.push_back(v.get<float>());
    return out;
}

/**
 * PlayCanvas's SOG (versions 2 and 3): meta.json beside WebP textures, one texel a splat. Positions are 16 bits split over
 * two textures, between bounds of sign(x) ln(|x| + 1); scales and colours index 256-entry codebooks; rotations are the
 * smallest three components (v2) or an exp map (v3); higher SH come from a palette of centroids.
 */
SplatSet readSogMeta(const json& meta, const std::function<std::vector<uint8_t>(const std::string&)>& load, int maxDegree)
{
    const int version = meta.value("version", 0);
    if (version != 2 && version != 3)
        throw std::runtime_error(version == 0 ? "SOG version 1 is not supported. Save it again from SuperSplat" : "SOG version " + std::to_string(version) + " is not supported");
    const size_t n = meta.at("count").get<size_t>();
    const json& means = meta.at("means");
    const std::vector<uint8_t> lo = sogTexture(load, means.at("files")[0], n), hi = sogTexture(load, means.at("files")[1], n);
    const std::vector<uint8_t> quats = sogTexture(load, meta.at("quats").at("files")[0], n);
    const std::vector<uint8_t> scales = sogTexture(load, meta.at("scales").at("files")[0], n);
    const std::vector<uint8_t> sh0 = sogTexture(load, meta.at("sh0").at("files")[0], n);
    const std::vector<float> scaleCode = floats(meta.at("scales").at("codebook")), colorCode = floats(meta.at("sh0").at("codebook"));
    const std::vector<float> mins = floats(means.at("mins")), maxs = floats(means.at("maxs"));
    if (scaleCode.size() < 256 || colorCode.size() < 256 || mins.size() < 3 || maxs.size() < 3)
        throw std::runtime_error("SOG meta.json is missing codebooks or bounds");
    int bands = 0;
    std::vector<uint8_t> centroids, labels;
    std::vector<float> shCode;
    int centroidWidth = 0, paletteCount = 0;
    if (meta.contains("shN") && maxDegree > 0)
    {
        const json& shn = meta["shN"];
        bands = std::clamp(shn.value("bands", 0), 0, 3);
        if (bands > 0)
        {
            shCode = floats(shn.at("codebook"));
            const std::vector<uint8_t> file = load(shn.at("files")[0]);
            std::string err;
            const image::Image c = image::decodeWebp(file.data(), file.size(), &err);
            if (c.width == 0)
                throw std::runtime_error("SOG SH centroids: " + err);
            centroidWidth = c.width;
            centroids.resize(c.rgba.size());
            for (size_t i = 0; i < centroids.size(); ++i)
                centroids[i] = uint8_t(std::lround(c.rgba[i] * 255.0f));
            labels = sogTexture(load, shn.at("files")[1], n);
            paletteCount = shn.value("count", 0);
        }
    }
    SplatSet s;
    s.format = "SOG v" + std::to_string(version);
    s.frame = Frame::YDown;
    const int fileCoeffs = shRestCount(bands);
    s.shDegree = std::min(bands, std::max(maxDegree, 0));
    const int coeffs = shRestCount(s.shDegree);
    s.resize(n);
    auto unlog = [](float v) {
        const float e = std::exp(std::abs(v)) - 1.0f;
        return v < 0.0f ? -e : e;
    };
    constexpr int order[4][3] = {{1, 2, 3}, {0, 2, 3}, {0, 1, 3}, {0, 1, 2}};
    for (size_t i = 0; i < n; ++i)
    {
        const size_t t = i * 4;
        for (int c = 0; c < 3; ++c)
        {
            const float q = float(lo[t + size_t(c)] | (hi[t + size_t(c)] << 8)) / 65535.0f;
            s.position[i][c] = unlog(mins[size_t(c)] + (maxs[size_t(c)] - mins[size_t(c)]) * q);
        }
        float wxyz[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        if (version == 3)
        {
            const float px = (quats[t] - 128.0f) / 127.0f, py = (quats[t + 1] - 128.0f) / 127.0f, pz = (quats[t + 2] - 128.0f) / 127.0f;
            const float r = std::sqrt(px * px + py * py + pz * pz), half = 1.57079632679f * r;
            const float k = r > 1e-12f ? std::sin(half) / r : 1.57079632679f;
            wxyz[0] = std::cos(half), wxyz[1] = px * k, wxyz[2] = py * k, wxyz[3] = pz * k;
        }
        else if (quats[t + 3] >= 252)
        {
            const int largest = quats[t + 3] - 252;
            float sum = 0.0f;
            for (int k = 0; k < 3; ++k)
            {
                const float v = (quats[t + size_t(k)] / 255.0f * 2.0f - 1.0f) / std::sqrt(2.0f);
                wxyz[order[largest][k]] = v;
                sum += v * v;
            }
            wxyz[largest] = std::sqrt(std::max(0.0f, 1.0f - sum));
        }
        s.rotation[i] = glm::normalize(glm::quat(wxyz[0], wxyz[1], wxyz[2], wxyz[3]));
        s.scale[i] = glm::exp(glm::vec3(scaleCode[scales[t]], scaleCode[scales[t + 1]], scaleCode[scales[t + 2]]));
        s.color[i] = glm::vec3(0.5f) + kShC0 * glm::vec3(colorCode[sh0[t]], colorCode[sh0[t + 1]], colorCode[sh0[t + 2]]);
        const float a = sh0[t + 3];
        s.opacity[i] = std::min(version == 3 ? (a / 204.0f) * (a / 204.0f) : a / 255.0f, 1.0f);
        if (coeffs > 0)
        {
            const int label = labels[t] | (labels[t + 1] << 8) | (version == 3 ? labels[t + 2] << 16 : 0);
            float* out = s.sh.data() + i * size_t(coeffs) * 3;
            if (label < paletteCount)
            {
                const int fc = fileCoeffs / 3;
                const size_t row = size_t(label / 64), column = size_t(label % 64) * size_t(fc);
                for (int k = 0; k < coeffs; ++k)
                {
                    const size_t idx = (row * size_t(centroidWidth) + column + size_t(k)) * 4;
                    if (idx + 2 >= centroids.size())
                        break;
                    for (int c = 0; c < 3; ++c)
                        out[k * 3 + c] = shCode[centroids[idx + size_t(c)]];
                }
            }
        }
    }
    return s;
}

SplatSet readSog(const fs::path& path, int maxDegree)
{
    std::string ext = lower(path.extension().string());
    if (ext == ".json")
    {
        const fs::path dir = path.parent_path();
        const std::vector<uint8_t> bytes = readAll(path);
        const json meta = json::parse(bytes.begin(), bytes.end());
        return readSogMeta(meta, [&](const std::string& name) { return readAll(dir / name); }, maxDegree);
    }
    mz_zip_archive zip{};
    const std::vector<uint8_t> archive = readAll(path);
    if (!mz_zip_reader_init_mem(&zip, archive.data(), archive.size(), 0))
        throw std::runtime_error("SOG is not a readable zip");
    auto load = [&](const std::string& name) {
        size_t size = 0;
        void* data = mz_zip_reader_extract_file_to_heap(&zip, name.c_str(), &size, 0);
        if (!data)
            throw std::runtime_error("SOG has no " + name);
        std::vector<uint8_t> out(static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + size);
        mz_free(data);
        return out;
    };
    try
    {
        const std::vector<uint8_t> metaBytes = load("meta.json");
        const json meta = json::parse(metaBytes.begin(), metaBytes.end());
        SplatSet s = readSogMeta(meta, load, maxDegree);
        mz_zip_reader_end(&zip);
        return s;
    }
    catch (...)
    {
        mz_zip_reader_end(&zip);
        throw;
    }
}
} // namespace

void SplatSet::resize(size_t n)
{
    position.resize(n);
    scale.resize(n, glm::vec3(1.0f));
    rotation.resize(n, glm::quat(1, 0, 0, 0));
    opacity.resize(n, 1.0f);
    color.resize(n, glm::vec3(0.8f));
    sh.resize(n * size_t(shRestCount(shDegree)) * 3, 0.0f);
}

void SplatSet::filter(const std::vector<char>& keep)
{
    const size_t coeffs = size_t(shRestCount(shDegree)) * 3;
    size_t out = 0;
    for (size_t i = 0; i < size(); ++i)
    {
        if (!keep[i])
            continue;
        if (out != i)
        {
            position[out] = position[i];
            scale[out] = scale[i];
            rotation[out] = rotation[i];
            opacity[out] = opacity[i];
            color[out] = color[i];
            if (coeffs)
                std::copy_n(sh.begin() + std::ptrdiff_t(i * coeffs), coeffs, sh.begin() + std::ptrdiff_t(out * coeffs));
        }
        ++out;
    }
    resize(out);
    position.shrink_to_fit();
}

void SplatSet::covariance(size_t i, float out[6]) const
{
    const glm::mat3 r = glm::mat3_cast(rotation[i]);
    const glm::vec3 s = scale[i];
    const glm::mat3 m(r[0] * s.x, r[1] * s.y, r[2] * s.z);
    const glm::mat3 c = m * glm::transpose(m);
    out[0] = c[0][0], out[1] = c[0][1], out[2] = c[0][2], out[3] = c[1][1], out[4] = c[1][2], out[5] = c[2][2];
}

glm::vec3 SplatSet::normal(size_t i) const
{
    const glm::vec3 s = scale[i];
    const int axis = s.x <= s.y && s.x <= s.z ? 0 : s.y <= s.z ? 1 : 2;
    return glm::mat3_cast(rotation[i])[axis];
}

bool isSplatPly(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::string head(16384, '\0');
    in.read(head.data(), std::streamsize(head.size()));
    head.resize(size_t(in.gcount()));
    const size_t end = head.find("end_header");
    if (head.compare(0, 3, "ply") != 0 || end == std::string::npos)
        return false;
    const std::string h = head.substr(0, end);
    return h.find("property float f_dc_0") != std::string::npos || h.find("packed_position") != std::string::npos ||
           (h.find("scale_0") != std::string::npos && h.find("rot_0") != std::string::npos);
}

bool readable(const fs::path& path)
{
    const std::string ext = lower(path.extension().string());
    return ext == ".splat" || ext == ".spz" || ext == ".sog" || (ext == ".ply" && isSplatPly(path)) ||
           (ext == ".json" && lower(path.filename().string()) == "meta.json");
}

SplatSet readSplats(const fs::path& path, int maxShDegree)
{
    LILA_ZONE();
    const std::string ext = lower(path.extension().string());
    if (ext == ".ply")
        return readPly(path, maxShDegree);
    if (ext == ".sog" || ext == ".json")
        return readSog(path, maxShDegree);
    SplatSet s;
    if (ext == ".spz")
        s = readSpz(readAll(path));
    else if (ext == ".splat")
        s = readDotSplat(readAll(path));
    else
        throw std::runtime_error("not a splat file: " + path.filename().string());
    return s.shDegree > maxShDegree ? truncateSh(std::move(s), maxShDegree) : s;
}

void writePly(const fs::path& path, const SplatSet& s)
{
    std::ofstream out(path, std::ios::binary);
    if (!out)
        throw std::runtime_error("can't write " + path.string());
    const int coeffs = shRestCount(s.shDegree);
    std::string header = "ply\nformat binary_little_endian 1.0\nelement vertex " + std::to_string(s.size()) + "\n";
    for (const char* p : {"x", "y", "z", "nx", "ny", "nz", "f_dc_0", "f_dc_1", "f_dc_2"})
        header += std::string("property float ") + p + "\n";
    for (int k = 0; k < coeffs * 3; ++k)
        header += "property float f_rest_" + std::to_string(k) + "\n";
    for (const char* p : {"opacity", "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"})
        header += std::string("property float ") + p + "\n";
    header += "end_header\n";
    out.write(header.data(), std::streamsize(header.size()));
    std::vector<float> rec(size_t(17 + coeffs * 3));
    for (size_t i = 0; i < s.size(); ++i)
    {
        size_t k = 0;
        const glm::vec3 p = s.position[i], dc = (s.color[i] - 0.5f) / kShC0, sc = glm::log(glm::max(s.scale[i], glm::vec3(1e-12f)));
        const glm::quat q = s.rotation[i];
        for (float v : {p.x, p.y, p.z, 0.0f, 0.0f, 0.0f, dc.x, dc.y, dc.z})
            rec[k++] = v;
        const float* sh = s.sh.data() + i * size_t(coeffs) * 3;
        for (int c = 0; c < 3; ++c)
            for (int j = 0; j < coeffs; ++j)
                rec[k++] = sh[j * 3 + c];
        for (float v : {logit(s.opacity[i]), sc.x, sc.y, sc.z, q.w, q.x, q.y, q.z})
            rec[k++] = v;
        out.write(reinterpret_cast<const char*>(rec.data()), std::streamsize(rec.size() * sizeof(float)));
    }
    if (!out)
        throw std::runtime_error("can't write " + path.string());
}
} // namespace lila::splat
