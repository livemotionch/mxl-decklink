// SPDX-License-Identifier: MIT
// `mxl-decklink --diagnose` (SPECIFICATION.md §3.10.1): a read-only look at
// the DeckLink device nodes, the API library and the devices it enumerates,
// printed as one JSON document of checks and facts. Nothing is opened,
// enabled or configured, so it may run next to an instance that is on air.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "config/config.hpp"

namespace mxldl::dl::diag
{
    /// One sub-device as the SDK enumerates it. Optional fields stay unset
    /// when the SDK does not report them (they are left out of the JSON).
    struct Device
    {
        /// The card it belongs to, counted as MXL_DECKLINK_CARD_INDEX counts
        /// (cardIndexes()).
        int cardIndex = 0;
        std::string displayName;
        std::string modelName;
        std::optional<std::uint32_t> persistentId; // BMDDeckLinkPersistentID
        std::optional<std::int64_t> deviceGroupId; // BMDDeckLinkDeviceGroupID
        /// Position within the card, as CHx_SUBDEVICE_INDEX counts.
        int subDeviceIndex = 0;
        std::optional<std::int64_t> subDevices; // BMDDeckLinkNumberOfSubDevices
        std::optional<std::int64_t> topologicalId; // BMDDeckLinkTopologicalID
        std::optional<std::string> profile; // active profile (BMDDeckLinkProfileID)
        bool captureBusy = false; // bmdDeckLinkStatusBusy (another process)
        bool playbackBusy = false;
    };

    struct Library
    {
        bool loaded = false;
        std::string path;
        std::string apiVersion;
        std::string error; // dlopen's message when it was not found
    };

    struct Input
    {
        std::string backend = "sdk";
        bool deviceDirPresent = false;
        int deviceNodeCount = 0; // entries in /dev/blackmagic
        Library library;
        bool enumerated = false; // the iterator ran to the end
        std::string enumerationError; // why it did not (timeout, iterator)
        std::vector<Device> devices;
        std::optional<std::string> driverVersion; // /sys/module/blackmagic*/version
        std::string driverVersionPath;
    };

    struct Check
    {
        std::string id;
        std::string title;
        std::string status; // ok, warn, fail, na
        std::string detail;
    };

    /// Card index per enumerated device: distinct device group ids in
    /// enumeration order (a device without a group id counts as group 0).
    /// The SDK backend's openCard() selects MXL_DECKLINK_CARD_INDEX with it.
    std::vector<int> cardIndexes(std::vector<std::int64_t> const& groupIdsInEnumerationOrder);

    /// "one-half-duplex" etc. for a BMDProfileID, as MXL_DECKLINK_CARD_PROFILE
    /// names them ("two-full-duplex" has no setting of its own).
    std::optional<std::string> profileName(std::uint32_t bmdProfileId);

    std::vector<Check> buildChecks(Input const& in);
    /// {"checks":[...],"facts":{...}} on one line.
    std::string toJson(Input const& in);

    /// Gathers everything for the configured backend (MXL_DECKLINK_BACKEND;
    /// sdk by default), waiting at most `timeoutMs` for the SDK.
    Input collect(config::EnvReader const& env, int timeoutMs);

    /// The SDK part (sdkbackend.cpp). Loads libDeckLinkAPI.so and reads its
    /// version.
    Library loadSdkLibrary();
    /// Enumerates with IDeckLinkIterator and reads attributes and status only
    /// (cardIndex and subDeviceIndex are filled in by the caller).
    struct Enumerated
    {
        Device device;
        std::int64_t groupKey = 0; // device group id, 0 when not reported
        std::int64_t subDeviceIndexAttr = 0; // BMDDeckLinkSubDeviceIndex
    };
    std::vector<Enumerated> enumerateSdk();

    /// Fills cardIndex and subDeviceIndex as openCard() does and orders the
    /// devices by card, then sub-device.
    std::vector<Device> assignIndexes(std::vector<Enumerated> enumerated);

    /// Runs the mode: prints the JSON to stdout, returns the exit code (0).
    int run(config::EnvReader const& env);
}
