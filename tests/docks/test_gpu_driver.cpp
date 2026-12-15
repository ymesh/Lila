#include <doctest/doctest.h>

#include "core/Paths.h"
#include "ui/GpuDriverCheck.h"

#include <fstream>

using namespace lila::ui;
using nlohmann::json;

TEST_CASE("gpu driver: versions parse and order as Windows shows them")
{
    auto v = gpuDriver::parseVersion("31.0.101.4314");
    REQUIRE(v);
    CHECK(gpuDriver::versionText(*v) == "31.0.101.4314");
    CHECK(*gpuDriver::parseVersion("32.0.101.6556") > *v);
    CHECK_FALSE(gpuDriver::parseVersion("31.0.101"));
    CHECK_FALSE(gpuDriver::parseVersion("31.0.101.x"));
}

TEST_CASE("gpu driver: the GPU's line and how far behind it is")
{
    const json list = {{"updated", "2026-11-30"},
                       {"vendors",
                        {{"0x8086",
                          {{"name", "Intel"},
                           {"lines",
                            {{{"name", "Arc & Iris Xe"}, {"match", R"(Arc|Iris\(R\) Xe)"}, {"download", "https://a"},
                              {"releases", {{{"windows", "32.0.101.6556"}}, {{"windows", "32.0.101.6300"}}, {{"windows", "31.0.101.4314"}}}}},
                             {{"name", "Legacy"}, {"download", "https://b"}, {"releases", {{{"windows", "31.0.101.2130"}}}}}}}}}}}};
    auto xe = gpuDriver::lineFor(list, 0x8086, "Intel(R) Iris(R) Xe Graphics");
    REQUIRE(xe);
    CHECK(xe->name == "Arc & Iris Xe");
    CHECK(gpuDriver::releasesBehind(*xe, *gpuDriver::parseVersion("31.0.101.4314")) == 2);
    CHECK(gpuDriver::releasesBehind(*xe, *gpuDriver::parseVersion("32.0.101.6556")) == 0);
    auto uhd = gpuDriver::lineFor(list, 0x8086, "Intel(R) UHD Graphics 630");
    REQUIRE(uhd);
    CHECK(uhd->name == "Legacy");
    CHECK_FALSE(gpuDriver::lineFor(list, 0x10DE, "NVIDIA GeForce RTX 5080"));
}

TEST_CASE("gpu driver: the shipped list loads and every release parses")
{
    std::ifstream f(lila::paths::resourcesDir() / "gpu-drivers.json");
    REQUIRE(f);
    const json list = json::parse(f, nullptr, false);
    REQUIRE(list.is_object());
    auto lineName = [&](uint32_t vendor, const char* gpu) {
        auto l = gpuDriver::lineFor(list, vendor, gpu);
        return l ? l->name : std::string();
    };
    CHECK(lineName(0x10DE, "NVIDIA GeForce RTX 5080") == "NVIDIA GeForce Game Ready");
    CHECK(lineName(0x10DE, "NVIDIA GeForce GTX 1660 Ti") == "NVIDIA GeForce Game Ready");
    CHECK(lineName(0x10DE, "NVIDIA GeForce GTX 1080 Ti") == "NVIDIA GeForce GTX 700, 900 and 10 Series");
    CHECK(lineName(0x10DE, "NVIDIA GeForce GTX 980") == "NVIDIA GeForce GTX 700, 900 and 10 Series");
    CHECK(lineName(0x10DE, "NVIDIA RTX A4000").empty());
    CHECK(lineName(0x1002, "AMD Radeon RX 9070 XT") == "AMD Radeon RX 7000 and newer");
    CHECK(lineName(0x1002, "AMD Radeon(TM) RX 7900 XTX") == "AMD Radeon RX 7000 and newer");
    CHECK(lineName(0x1002, "AMD Radeon RX 6800") == "AMD Radeon RX 5000 and 6000");
    CHECK(lineName(0x1002, "AMD Radeon RX 580 Series").empty());
    CHECK(lineName(0x1002, "AMD Radeon(TM) Graphics").empty());
    CHECK(lineName(0x8086, "Intel(R) Iris(R) Xe Graphics") == "Intel 11th-14th Gen Processor Graphics");
    CHECK(lineName(0x8086, "Intel(R) Arc(TM) B580 Graphics") == "Intel Arc Graphics");
    CHECK(lineName(0x8086, "Intel(R) UHD Graphics 630") == "Intel 7th-10th Gen Processor Graphics");
    // The last driver both AMD branches share is behind the older branch's releases, though its version is higher.
    auto legacy = gpuDriver::lineFor(list, 0x1002, "AMD Radeon RX 6800");
    CHECK(gpuDriver::releasesBehind(*legacy, *gpuDriver::parseVersion("32.0.22021.1009")) > 5);
    CHECK(gpuDriver::releasesBehind(*legacy, *gpuDriver::parseVersion("32.0.21045.26001")) == 0);
    // A release newer than the list's newest is up to date, though the shared driver's version is higher still.
    CHECK(gpuDriver::releasesBehind(*legacy, *gpuDriver::parseVersion("32.0.21045.29003")) == 0);
    for (const auto& [id, vendor] : list["vendors"].items())
        for (const json& line : vendor["lines"])
        {
            CAPTURE(id);
            CHECK_FALSE(line.value("download", std::string()).empty());
            for (const json& r : line["releases"])
                CHECK(gpuDriver::parseVersion(r.value("windows", std::string())));
        }
}
