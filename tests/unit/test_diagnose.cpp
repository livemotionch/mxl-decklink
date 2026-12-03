// SPDX-License-Identifier: MIT
#include <doctest/doctest.h>

#include "decklink/diagnose.hpp"

using namespace mxldl::dl::diag;

namespace
{
    Check checkById(std::vector<Check> const& checks, std::string const& id)
    {
        for (auto const& c : checks)
        {
            if (c.id == id)
            {
                return c;
            }
        }
        FAIL("no check " << id);
        return {};
    }

    bool hasCheck(std::vector<Check> const& checks, std::string const& id)
    {
        for (auto const& c : checks)
        {
            if (c.id == id)
            {
                return true;
            }
        }
        return false;
    }

    Enumerated dev(std::string name, std::int64_t group, std::int64_t subAttr)
    {
        Enumerated e;
        e.device.displayName = std::move(name);
        e.device.modelName = "DeckLink Quad 2";
        e.device.deviceGroupId = group;
        e.device.persistentId = static_cast<std::uint32_t>(group + subAttr);
        e.groupKey = group;
        e.subDeviceIndexAttr = subAttr;
        return e;
    }
}

TEST_CASE("diagnose: card index counts distinct device groups in enumeration order")
{
    CHECK(cardIndexes({}).empty());
    CHECK(cardIndexes({7, 7, 3, 7, 3, 9}) == std::vector<int>{0, 0, 1, 0, 1, 2});
    CHECK(cardIndexes({0, 0}) == std::vector<int>{0, 0});
}

TEST_CASE("diagnose: sub-device index follows BMDDeckLinkSubDeviceIndex within the card")
{
    // Card B (group 20) enumerates first, card A's sub-devices out of order.
    auto const devices = assignIndexes({dev("B (1)", 20, 0), dev("A (2)", 10, 1), dev("A (1)", 10, 0), dev("B (2)", 20, 1)});
    REQUIRE(devices.size() == 4);
    CHECK(devices[0].displayName == "B (1)");
    CHECK(devices[0].cardIndex == 0);
    CHECK(devices[0].subDeviceIndex == 0);
    CHECK(devices[1].displayName == "B (2)");
    CHECK(devices[1].subDeviceIndex == 1);
    CHECK(devices[2].displayName == "A (1)");
    CHECK(devices[2].cardIndex == 1);
    CHECK(devices[2].subDeviceIndex == 0);
    CHECK(devices[3].displayName == "A (2)");
    CHECK(devices[3].subDeviceIndex == 1);
}

TEST_CASE("diagnose: profile names")
{
    CHECK(profileName(0x31646864) == std::optional<std::string>("one-half-duplex"));
    CHECK(profileName(0x34646864) == std::optional<std::string>("four-half-duplex"));
    CHECK_FALSE(profileName(0).has_value());
}

TEST_CASE("diagnose: no Desktop Video, no device nodes")
{
    Input in;
    in.library.error = "libDeckLinkAPI.so: cannot open shared object file: No such file or directory";
    auto const checks = buildChecks(in);
    CHECK(checkById(checks, "device_nodes").status == "fail");
    CHECK(checkById(checks, "library").status == "na");
    CHECK(checkById(checks, "library").detail.find("DECKLINK_LIB_MODE=hostmount") != std::string::npos);
    CHECK(checkById(checks, "devices").status == "na");
    CHECK_FALSE(hasCheck(checks, "library_driver_match"));
    CHECK(toJson(in) ==
          "{\"checks\":["
          "{\"id\":\"device_nodes\",\"title\":\"DeckLink device nodes\",\"status\":\"fail\",\"detail\":\"" +
              checkById(checks, "device_nodes").detail +
              "\"},"
              "{\"id\":\"library\",\"title\":\"DeckLink API library\",\"status\":\"na\",\"detail\":\"" +
              checkById(checks, "library").detail +
              "\"},"
              "{\"id\":\"devices\",\"title\":\"DeckLink devices (SDK)\",\"status\":\"na\",\"detail\":\"the DeckLink API library is not loaded\"}"
              "],\"facts\":{\"library\":{\"loaded\":false},\"devices\":[]}}");
}

TEST_CASE("diagnose: the library loads but enumerates nothing")
{
    Input in;
    in.deviceDirPresent = true;
    in.deviceNodeCount = 8;
    in.library = {true, "/usr/lib/libDeckLinkAPI.so", "16.6a3", ""};
    in.enumerated = true;
    auto const checks = buildChecks(in);
    CHECK(checkById(checks, "device_nodes").status == "ok");
    CHECK(checkById(checks, "device_nodes").detail == "8 device nodes in /dev/blackmagic");
    CHECK(checkById(checks, "library").detail == "libDeckLinkAPI 16.6a3 (/usr/lib/libDeckLinkAPI.so)");
    auto const devices = checkById(checks, "devices");
    CHECK(devices.status == "fail");
    // The causes in their order: firmware, library vs driver, helper.
    auto const firmware = devices.detail.find("firmware version mismatch");
    auto const skew = devices.detail.find("differs from the loaded kernel driver");
    auto const helper = devices.detail.find("DesktopVideoHelper");
    REQUIRE(firmware != std::string::npos);
    REQUIRE(skew != std::string::npos);
    REQUIRE(helper != std::string::npos);
    CHECK(firmware < skew);
    CHECK(skew < helper);
    CHECK(checkById(checks, "library_driver_match").status == "na");

    // Without device nodes the device check points there, not at firmware.
    in.deviceDirPresent = false;
    in.deviceNodeCount = 0;
    auto const noNodes = checkById(buildChecks(in), "devices");
    CHECK(noNodes.status == "fail");
    CHECK(noNodes.detail.find("no DeckLink device nodes") != std::string::npos);
    CHECK(noNodes.detail.find("firmware") == std::string::npos);
}

TEST_CASE("diagnose: devices and facts")
{
    Input in;
    in.deviceDirPresent = true;
    in.deviceNodeCount = 8;
    in.library = {true, "/usr/lib/libDeckLinkAPI.so", "16.6a3", ""};
    in.enumerated = true;
    in.driverVersion = "16.6a3";
    in.driverVersionPath = "/sys/module/blackmagic_io/version";
    Device d;
    d.cardIndex = 0;
    d.displayName = "DeckLink Quad 2 (1)";
    d.modelName = "DeckLink Quad 2";
    d.persistentId = 1234;
    d.deviceGroupId = 5678;
    d.subDeviceIndex = 0;
    d.subDevices = 8;
    d.topologicalId = 9012;
    d.profile = "one-half-duplex";
    d.playbackBusy = true;
    Device bare;
    bare.cardIndex = 1;
    bare.displayName = "DeckLink Mini \"Recorder\"";
    bare.modelName = "DeckLink Mini Recorder";
    in.devices = {d, bare};
    auto const checks = buildChecks(in);
    CHECK(checkById(checks, "devices").detail == "2 devices on 2 cards");
    CHECK(checkById(checks, "library_driver_match").status == "ok");
    CHECK(toJson(in).find(
              "\"facts\":{\"library\":{\"loaded\":true,\"path\":\"/usr/lib/libDeckLinkAPI.so\",\"api_version\":\"16.6a3\"},"
              "\"driver\":{\"version\":\"16.6a3\",\"path\":\"/sys/module/blackmagic_io/version\"},"
              "\"devices\":["
              "{\"card_index\":0,\"display_name\":\"DeckLink Quad 2 (1)\",\"model_name\":\"DeckLink Quad 2\",\"persistent_id\":1234,"
              "\"device_group_id\":5678,\"sub_device_index\":0,\"sub_devices\":8,\"topological_id\":9012,\"profile\":\"one-half-duplex\","
              "\"busy\":[\"playback\"]},"
              "{\"card_index\":1,\"display_name\":\"DeckLink Mini \\\"Recorder\\\"\",\"model_name\":\"DeckLink Mini Recorder\",\"sub_device_index\":0}"
              "]}}") != std::string::npos);

    in.driverVersion = "15.3";
    CHECK(checkById(buildChecks(in), "library_driver_match").status == "warn");
    in.driverVersion = "16.6";
    CHECK(checkById(buildChecks(in), "library_driver_match").status == "ok");
    in.driverVersion = "16.61";
    CHECK(checkById(buildChecks(in), "library_driver_match").status == "warn");
}

TEST_CASE("diagnose: the mock backend lists its card")
{
    auto const in = collect(
        [](std::string const& key) -> std::optional<std::string> {
            if (key == "MXL_DECKLINK_BACKEND")
            {
                return "mock";
            }
            if (key == "MOCK_SUBDEVICE_COUNT")
            {
                return "2";
            }
            return std::nullopt;
        },
        1000);
    REQUIRE(in.devices.size() == 2);
    CHECK(in.devices[1].subDeviceIndex == 1);
    auto const checks = buildChecks(in);
    CHECK(checkById(checks, "devices").status == "ok");
    CHECK(checkById(checks, "library").status == "na");
}
