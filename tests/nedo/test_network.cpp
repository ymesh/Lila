#include "nedo/Network.h"

#include <doctest/doctest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace lila;

namespace
{
const std::filesystem::path kData = std::filesystem::path(LILA_SOURCE_DIR) / "tests" / "data" / "nedo";

std::vector<std::vector<double>> readRows(const std::filesystem::path& file)
{
    std::ifstream in(file);
    std::vector<std::vector<double>> rows;
    std::string line;
    while (std::getline(in, line))
    {
        std::istringstream s(line);
        std::vector<double> row;
        double v;
        while (s >> v)
            row.push_back(v);
        if (!row.empty())
            rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<glm::vec3> readVec3(const std::filesystem::path& file)
{
    std::vector<glm::vec3> out;
    for (const auto& r : readRows(file))
        out.emplace_back(float(r[0]), float(r[1]), float(r[2]));
    return out;
}
} // namespace

TEST_CASE("NeDO network matches PyTorch over three iterations")
{
    std::string error;
    const auto net = nedo::Network::load(kData / "random.lilanet", &error);
    REQUIRE_MESSAGE(net, error);
    CHECK(net->width() == 96);
    CHECK(net->packed().size() == 113574);

    std::vector<std::array<int, 2>> edges;
    for (const auto& r : readRows(kData / "edges.txt"))
        edges.push_back({int(r[0]), int(r[1])});
    const int n = 23 * 17;
    const nedo::Graph graph = nedo::Graph::fromEdges(n, edges);
    std::vector<uint8_t> pinned(size_t(n), 0);
    for (const auto& r : readRows(kData / "pinned.txt"))
        pinned[size_t(r[0])] = 1;

    nedo::History history;
    history.reset(n, net->initialScale());
    nedo::Scratch scratch;
    for (int it = 0; it < 3; ++it)
    {
        const auto g = readVec3(kData / ("gradient" + std::to_string(it) + ".txt"));
        const auto expected = readVec3(kData / ("update" + std::to_string(it) + ".txt"));
        const auto scale = readRows(kData / ("logscale" + std::to_string(it) + ".txt"));
        std::vector<glm::vec3> update;
        nedo::propose(*net, graph, g, pinned, history, update, scratch);
        REQUIRE(update.size() == expected.size());
        double worst = 0.0, peak = 0.0;
        for (size_t i = 0; i < update.size(); ++i)
        {
            worst = std::max(worst, double(glm::length(update[i] - expected[i])));
            peak = std::max(peak, double(glm::length(expected[i])));
        }
        CHECK(worst <= 1e-4 * peak + 1e-12);
        for (int k = 0; k < 3; ++k)
            CHECK(history.logScale[k] == doctest::Approx(scale[size_t(k)][0]).epsilon(1e-5));
        std::vector<glm::vec3> applied = update;
        for (int i = 0; i < 5; ++i)
            applied[size_t(i)] *= 0.5f;
        history.commit(applied);
    }
}

TEST_CASE("NeDO network is deterministic and saves what it loads")
{
    const auto net = nedo::Network::load(kData / "random.lilanet");
    REQUIRE(net);
    const auto tmp = std::filesystem::temp_directory_path() / "lila_nedo_roundtrip.lilanet";
    REQUIRE(net->save(tmp));
    const auto again = nedo::Network::load(tmp);
    REQUIRE(again);
    CHECK(again->packed() == net->packed());
    std::filesystem::remove(tmp);

    const auto edgesRows = readRows(kData / "edges.txt");
    std::vector<std::array<int, 2>> edges;
    for (const auto& r : edgesRows)
        edges.push_back({int(r[0]), int(r[1])});
    const int n = 23 * 17;
    const auto graph = nedo::Graph::fromEdges(n, edges);
    const auto g = readVec3(kData / "gradient0.txt");
    std::vector<glm::vec3> a, b;
    nedo::Scratch s1, s2;
    nedo::History h1, h2;
    nedo::propose(*net, graph, g, {}, h1, a, s1);
    nedo::propose(*net, graph, g, {}, h2, b, s2);
    CHECK(a == b);
    CHECK(h1.logScale == h2.logScale);
}

TEST_CASE("NeDO fixed sums fold in the same order for any length")
{
    std::vector<float> v(1000);
    for (size_t i = 0; i < v.size(); ++i)
        v[i] = float(std::sin(double(i)) * 1e3);
    double plain = 0.0, magnitude = 0.0;
    for (float x : v)
    {
        plain += x;
        magnitude += std::abs(x);
    }
    CHECK(std::abs(nedo::fixedSum(v.data(), int(v.size())) - plain) < 1e-6 * magnitude);
    CHECK(nedo::fixedSum(v.data(), 0) == 0.0);
}
