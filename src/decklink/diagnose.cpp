// SPDX-License-Identifier: MIT
#include "decklink/diagnose.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <thread>

#include "decklink/device.hpp"
#include "util/logging.hpp"

namespace mxldl::dl::diag
{
    namespace
    {
        constexpr char const* kDeviceDir = "/dev/blackmagic";

        std::string jsonStr(std::string_view s)
        {
            return "\"" + log::jsonEscape(s) + "\"";
        }

        std::string trim(std::string s)
        {
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
            {
                s.pop_back();
            }
            return s;
        }

        /// Library and driver versions agree when one is the other or starts
        /// with it followed by a non-digit ("16.6" and "16.6a3").
        bool versionsMatch(std::string const& a, std::string const& b)
        {
            auto const prefixOf = [](std::string const& shorter, std::string const& longer) {
                return longer.rfind(shorter, 0) == 0 && (longer.size() == shorter.size() || !std::isdigit(static_cast<unsigned char>(longer[shorter.size()])));
            };
            return a == b || prefixOf(a, b) || prefixOf(b, a);
        }

        std::string const kNoDevicesCauses =
            "Likely causes, most likely first: "
            "(1) the card's firmware does not match the driver: the host's kernel log (dmesg) says \"firmware version mismatch\"; "
            "update it with DesktopVideoUpdateTool and power-cycle the host (a reboot is not enough); "
            "(2) the libDeckLinkAPI.so version differs from the loaded kernel driver (blackmagic_io): install one Desktop Video version "
            "and reload the driver or reboot; "
            "(3) DesktopVideoHelper is not running on the host.";
    }

    std::vector<int> cardIndexes(std::vector<std::int64_t> const& groupIdsInEnumerationOrder)
    {
        std::vector<std::int64_t> groups;
        std::vector<int> out;
        out.reserve(groupIdsInEnumerationOrder.size());
        for (auto const g : groupIdsInEnumerationOrder)
        {
            auto const it = std::find(groups.begin(), groups.end(), g);
            if (it == groups.end())
            {
                groups.push_back(g);
                out.push_back(static_cast<int>(groups.size() - 1));
            }
            else
            {
                out.push_back(static_cast<int>(it - groups.begin()));
            }
        }
        return out;
    }

    std::optional<std::string> profileName(std::uint32_t bmdProfileId)
    {
        // BMDProfileID FourCCs ('1dfd' …), spelled out so this file does not
        // need the SDK headers.
        switch (bmdProfileId)
        {
            case 0x31646664: return "one-full-duplex";
            case 0x31646864: return "one-half-duplex";
            case 0x32646664: return "two-full-duplex";
            case 0x32646864: return "two-half-duplex";
            case 0x34646864: return "four-half-duplex";
            default: return std::nullopt;
        }
    }

    std::vector<Device> assignIndexes(std::vector<Enumerated> enumerated)
    {
        std::vector<std::int64_t> groups;
        groups.reserve(enumerated.size());
        for (auto const& e : enumerated)
        {
            groups.push_back(e.groupKey);
        }
        auto const cards = cardIndexes(groups);
        for (std::size_t i = 0; i < enumerated.size(); ++i)
        {
            enumerated[i].device.cardIndex = cards[i];
        }
        // Within a card, by BMDDeckLinkSubDeviceIndex, as openCard() orders
        // the card's sub-devices (ties keep enumeration order).
        std::stable_sort(enumerated.begin(), enumerated.end(), [](Enumerated const& a, Enumerated const& b) {
            return a.device.cardIndex != b.device.cardIndex ? a.device.cardIndex < b.device.cardIndex : a.subDeviceIndexAttr < b.subDeviceIndexAttr;
        });
        std::vector<Device> out;
        int card = -1;
        int sub = 0;
        for (auto& e : enumerated)
        {
            sub = e.device.cardIndex == card ? sub + 1 : 0;
            card = e.device.cardIndex;
            e.device.subDeviceIndex = sub;
            out.push_back(std::move(e.device));
        }
        return out;
    }

    std::vector<Check> buildChecks(Input const& in)
    {
        std::vector<Check> checks;
        bool const mock = in.backend == "mock";

        Check nodes{"device_nodes", "DeckLink device nodes", "ok", ""};
        if (mock)
        {
            nodes.status = "na";
            nodes.detail = "MXL_DECKLINK_BACKEND=mock: no hardware is used";
        }
        else if (!in.deviceDirPresent)
        {
            nodes.status = "fail";
            nodes.detail = "/dev/blackmagic is missing in the container: the DeckLink device nodes are not mapped (--device /dev/blackmagic), "
                           "or the host has no DeckLink driver loaded";
        }
        else if (in.deviceNodeCount == 0)
        {
            nodes.status = "fail";
            nodes.detail = "/dev/blackmagic is there but empty: the driver sees no card";
        }
        else
        {
            nodes.detail = std::to_string(in.deviceNodeCount) + " device node" + (in.deviceNodeCount == 1 ? "" : "s") + " in /dev/blackmagic";
        }
        checks.push_back(nodes);

        Check lib{"library", "DeckLink API library", "ok", ""};
        if (mock)
        {
            lib.status = "na";
            lib.detail = "MXL_DECKLINK_BACKEND=mock: the DeckLink API is not used";
        }
        else if (!in.library.loaded)
        {
            lib.status = "na";
            lib.detail = "libDeckLinkAPI.so not found (looked in LD_LIBRARY_PATH, the ld.so cache, /lib and /usr/lib" +
                         (in.library.error.empty() ? std::string() : ": " + in.library.error) +
                         "). The host needs Blackmagic Desktop Video installed, its /usr/lib/libDeckLinkAPI.so bind-mounted into the container "
                         "with DECKLINK_LIB_MODE=hostmount.";
        }
        else
        {
            lib.detail = "libDeckLinkAPI " + (in.library.apiVersion.empty() ? std::string("(version unknown)") : in.library.apiVersion) + " (" +
                         (in.library.path.empty() ? std::string("libDeckLinkAPI.so") : in.library.path) + ")";
        }
        checks.push_back(lib);

        Check devices{"devices", "DeckLink devices (SDK)", "ok", ""};
        if (!mock && !in.library.loaded)
        {
            devices.status = "na";
            devices.detail = "the DeckLink API library is not loaded";
        }
        else if (!in.enumerated)
        {
            devices.status = "fail";
            devices.detail = in.enumerationError.empty() ? "enumeration failed" : in.enumerationError;
        }
        else if (in.devices.empty() && in.deviceNodeCount == 0)
        {
            devices.status = "fail";
            devices.detail = "the library enumerates no DeckLink device: the container has no DeckLink device nodes (see device_nodes)";
        }
        else if (in.devices.empty())
        {
            devices.status = "fail";
            devices.detail = std::string("the library loads but enumerates no DeckLink device") +
                             " although the driver has " + std::to_string(in.deviceNodeCount) + " device node" + (in.deviceNodeCount == 1 ? "" : "s") +
                             ". " + kNoDevicesCauses;
        }
        else
        {
            int cards = 0;
            for (auto const& d : in.devices)
            {
                cards = std::max(cards, d.cardIndex + 1);
            }
            devices.detail = std::to_string(in.devices.size()) + " device" + (in.devices.size() == 1 ? "" : "s") + " on " + std::to_string(cards) +
                             " card" + (cards == 1 ? "" : "s");
        }
        checks.push_back(devices);

        if (!mock && in.library.loaded && !in.library.apiVersion.empty())
        {
            Check match{"library_driver_match", "Library matches driver", "na", ""};
            if (!in.driverVersion)
            {
                match.detail = "the kernel driver's version is not readable in the container (/sys/module/blackmagic_io/version)";
            }
            else if (versionsMatch(in.library.apiVersion, *in.driverVersion))
            {
                match.status = "ok";
                match.detail = "library " + in.library.apiVersion + ", driver " + *in.driverVersion;
            }
            else
            {
                match.status = "warn";
                match.detail = "library " + in.library.apiVersion + ", driver " + *in.driverVersion + " (" + in.driverVersionPath +
                               "): bind-mount the host's libDeckLinkAPI.so of the same Desktop Video version as the loaded driver";
            }
            checks.push_back(match);
        }
        return checks;
    }

    std::string toJson(Input const& in)
    {
        std::string out = "{\"checks\":[";
        bool first = true;
        for (auto const& c : buildChecks(in))
        {
            out += first ? "" : ",";
            first = false;
            out += "{\"id\":" + jsonStr(c.id) + ",\"title\":" + jsonStr(c.title) + ",\"status\":" + jsonStr(c.status) + ",\"detail\":" + jsonStr(c.detail) +
                   "}";
        }
        out += "],\"facts\":{\"library\":{\"loaded\":";
        out += in.library.loaded ? "true" : "false";
        if (in.library.loaded && !in.library.path.empty())
        {
            out += ",\"path\":" + jsonStr(in.library.path);
        }
        if (in.library.loaded && !in.library.apiVersion.empty())
        {
            out += ",\"api_version\":" + jsonStr(in.library.apiVersion);
        }
        out += "}";
        if (in.driverVersion)
        {
            out += ",\"driver\":{\"version\":" + jsonStr(*in.driverVersion) + ",\"path\":" + jsonStr(in.driverVersionPath) + "}";
        }
        out += ",\"devices\":[";
        first = true;
        for (auto const& d : in.devices)
        {
            out += first ? "{" : ",{";
            first = false;
            out += "\"card_index\":" + std::to_string(d.cardIndex);
            out += ",\"display_name\":" + jsonStr(d.displayName);
            out += ",\"model_name\":" + jsonStr(d.modelName);
            if (d.persistentId)
            {
                out += ",\"persistent_id\":" + std::to_string(*d.persistentId);
            }
            if (d.deviceGroupId)
            {
                out += ",\"device_group_id\":" + std::to_string(*d.deviceGroupId);
            }
            out += ",\"sub_device_index\":" + std::to_string(d.subDeviceIndex);
            if (d.subDevices)
            {
                out += ",\"sub_devices\":" + std::to_string(*d.subDevices);
            }
            if (d.topologicalId)
            {
                out += ",\"topological_id\":" + std::to_string(*d.topologicalId);
            }
            if (d.profile)
            {
                out += ",\"profile\":" + jsonStr(*d.profile);
            }
            if (d.captureBusy || d.playbackBusy)
            {
                out += ",\"busy\":[";
                out += d.captureBusy ? "\"capture\"" : "";
                out += d.captureBusy && d.playbackBusy ? "," : "";
                out += d.playbackBusy ? "\"playback\"" : "";
                out += "]";
            }
            out += "}";
        }
        out += "]}}";
        return out;
    }

    Input collect(config::EnvReader const& env, int timeoutMs)
    {
        Input in;
        auto const backend = env("MXL_DECKLINK_BACKEND");
        in.backend = backend && !backend->empty() ? *backend : "sdk";

        std::error_code ec;
        in.deviceDirPresent = std::filesystem::is_directory(kDeviceDir, ec);
        if (in.deviceDirPresent)
        {
            for (auto it = std::filesystem::directory_iterator(kDeviceDir, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
            {
                ++in.deviceNodeCount;
            }
        }
        for (char const* path : {"/sys/module/blackmagic_io/version", "/sys/module/blackmagic/version"})
        {
            std::ifstream f(path);
            std::string line;
            if (f && std::getline(f, line) && !trim(line).empty())
            {
                in.driverVersion = trim(line);
                in.driverVersionPath = path;
                break;
            }
        }

        if (in.backend == "mock")
        {
            in.library.loaded = false;
            auto result = makeMockBackend(env)->openCard({});
            if (auto* card = std::get_if<std::unique_ptr<ICard>>(&result))
            {
                in.enumerated = true;
                for (std::size_t i = 0; i < (*card)->subDeviceCount(); ++i)
                {
                    auto const& info = (*card)->subDevice(i).info();
                    Device d;
                    d.cardIndex = 0;
                    d.displayName = info.displayName;
                    d.modelName = info.modelName;
                    d.persistentId = info.persistentId;
                    d.deviceGroupId = info.deviceGroupId;
                    d.subDeviceIndex = info.subDeviceIndexOnCard;
                    d.subDevices = static_cast<std::int64_t>((*card)->subDeviceCount());
                    in.devices.push_back(std::move(d));
                }
            }
            else
            {
                in.enumerationError = std::get<std::string>(result);
            }
            return in;
        }

        in.library = loadSdkLibrary();
        if (!in.library.loaded)
        {
            return in;
        }
        // Enumeration runs on a thread of its own so a library that hangs (no
        // DesktopVideoHelper, a wedged driver) still gives an answer in time.
        auto task = std::make_shared<std::packaged_task<std::vector<Enumerated>()>>([] { return enumerateSdk(); });
        auto future = task->get_future();
        std::thread([task] { (*task)(); }).detach();
        if (future.wait_for(std::chrono::milliseconds(timeoutMs)) != std::future_status::ready)
        {
            in.enumerationError = "the DeckLink API did not finish enumerating within " + std::to_string(timeoutMs / 1000) +
                                  " s (is DesktopVideoHelper running on the host? is the driver wedged? see dmesg)";
            return in;
        }
        in.enumerated = true;
        in.devices = assignIndexes(future.get());
        return in;
    }

    int run(config::EnvReader const& env)
    {
        constexpr int kTimeoutMs = 8000;
        auto const in = collect(env, kTimeoutMs);
        auto const json = toJson(in);
        ::fwrite(json.data(), 1, json.size(), stdout);
        ::fputc('\n', stdout);
        ::fflush(stdout);
        if (!in.enumerated && in.library.loaded && in.backend != "mock")
        {
            // A detached SDK thread may still hang in the library: do not
            // wait for it (or for the library's static destructors).
            std::_Exit(0);
        }
        return 0;
    }
}
