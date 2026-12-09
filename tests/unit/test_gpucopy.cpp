// SPDX-License-Identifier: MIT
// GPU_FLOWS (§3.12): the selector, the configuration, and a video writer
// whose GPU copy can't be set up (no libmxl-gpu or no CUDA here) writing its
// host grains exactly as without it.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include <doctest/doctest.h>

#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include "config/config.hpp"
#include "config/schema.hpp"
#include "mxlbridge/domain.hpp"
#include "mxlbridge/gpucopy.hpp"
#include "mxlbridge/videowriter.hpp"
#include "util/uuid.hpp"
#include "util/v210.hpp"

using namespace mxldl;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace
{
    config::EnvReader envOf(std::map<std::string, std::string> vars)
    {
        return [vars = std::move(vars)](std::string const& name) -> std::optional<std::string> {
            auto const it = vars.find(name);
            if (it == vars.end())
            {
                return std::nullopt;
            }
            return it->second;
        };
    }

    std::map<std::string, std::string> oneInput()
    {
        return {
            {"MXL_DECKLINK_CARD_ID", "0xa1b2c3d4"},
            {"CH0_DIRECTION", "input"},
            {"CH0_SUBDEVICE_INDEX", "0"},
            {"CH0_MXL_VIDEO_FLOW_ID", "5fbec3b1-1b0f-417d-9059-8b94a47197ed"},
            {"CH0_AF0_FLOW_ID", "b3bb5be7-9fe9-4324-a5bb-4c70e1084449"},
            {"CH0_AF0_CHANNEL_COUNT", "2"},
            {"CH0_AF0_MAP", "0,1"},
        };
    }
}

TEST_CASE("GPU_FLOWS selector: off, auto, ordinal, UUID")
{
    using K = mxlbridge::GpuSelector::Kind;
    CHECK(mxlbridge::parseGpuSelector("off")->kind == K::Off);
    CHECK(mxlbridge::parseGpuSelector("")->kind == K::Off);
    CHECK_FALSE(mxlbridge::parseGpuSelector("off")->enabled());
    CHECK(mxlbridge::parseGpuSelector("auto")->kind == K::Auto);
    auto const one = mxlbridge::parseGpuSelector("1");
    REQUIRE(one);
    CHECK(one->kind == K::Ordinal);
    CHECK(one->ordinal == 1);
    CHECK(mxlbridge::parseGpuSelector("63")->ordinal == 63);
    CHECK_FALSE(mxlbridge::parseGpuSelector("64"));
    CHECK_FALSE(mxlbridge::parseGpuSelector("on"));
    CHECK_FALSE(mxlbridge::parseGpuSelector("GPU-dd76e4a4"));

    // As nvidia-smi -L prints it, and as bare hex.
    auto const u = mxlbridge::parseGpuSelector("GPU-dd76e4a4-012f-9478-e50a-d40fdd00eb56");
    REQUIRE(u);
    CHECK(u->kind == K::Uuid);
    CHECK(u->uuid[0] == 0xdd);
    CHECK(u->uuid[15] == 0x56);
    CHECK(mxlbridge::gpuUuidString(u->uuid) == "GPU-dd76e4a4-012f-9478-e50a-d40fdd00eb56");
    auto const bare = mxlbridge::parseGpuSelector("DD76E4A4012F9478E50AD40FDD00EB56");
    REQUIRE(bare);
    CHECK(bare->uuid == u->uuid);
}

TEST_CASE("GPU_FLOWS configuration: default off, validated, a card-wide (restart) setting")
{
    auto vars = oneInput();
    auto const off = config::loadConfig(envOf(vars));
    CHECK(off.gpuFlows == "off");

    vars["GPU_FLOWS"] = "auto";
    auto const autoCfg = config::loadConfig(envOf(vars));
    CHECK(autoCfg.gpuFlows == "auto");
    CHECK_FALSE(config::globalPartEquals(off, autoCfg));

    vars["GPU_FLOWS"] = "GPU-dd76e4a4-012f-9478-e50a-d40fdd00eb56";
    CHECK(config::loadConfig(envOf(vars)).gpuFlows == "GPU-dd76e4a4-012f-9478-e50a-d40fdd00eb56");
    vars["GPU_FLOWS"] = "0";
    CHECK(config::loadConfig(envOf(vars)).gpuFlows == "0");
    vars["GPU_FLOWS"] = "nvidia";
    CHECK_THROWS_AS(config::loadConfig(envOf(vars)), config::ConfigError);

    bool inSchema = false;
    for (auto const& m : config::settingsSchema())
    {
        if (m.key == "GPU_FLOWS")
        {
            inSchema = true;
            CHECK(m.kind == config::SettingKind::Global);
            CHECK(m.defaultValue == "off");
        }
    }
    CHECK(inSchema);
}

TEST_CASE("GpuCopy: status JSON")
{
    mxlbridge::GpuCopyView v;
    v.state = "active";
    v.gpu = 0;
    v.gpuUuid = "GPU-dd76e4a4-012f-9478-e50a-d40fdd00eb56";
    v.slots = 16;
    v.readers = true;
    v.uploads = 500;
    v.uploadsPerSecond = 50;
    v.uploadMs = 0.75;
    auto const j = mxlbridge::gpuCopyJson(v);
    CHECK(j.find("\"state\":\"active\"") != std::string::npos);
    CHECK(j.find("\"gpu\":0") != std::string::npos);
    CHECK(j.find("\"slots\":16") != std::string::npos);
    CHECK(j.find("\"readers\":true") != std::string::npos);
    CHECK(j.find("\"uploads_per_s\":50.000") != std::string::npos);
    CHECK(j.find("\"upload_ms\":0.750") != std::string::npos);
    mxlbridge::GpuCopyView off;
    CHECK(mxlbridge::gpuCopyJson(off).find("\"gpu\":null") != std::string::npos);
}

TEST_CASE("GpuCopy: a video writer whose copy can't be set up writes its host grains as before")
{
    fs::path const path = fs::path(fs::is_directory("/dev/shm") ? "/dev/shm" : fs::temp_directory_path()) /
                          ("mxldl-gpucopy-" + std::to_string(::getpid()));
    fs::remove_all(path);
    {
        mxlbridge::Domain domain(path.string());
        mxlbridge::VideoFlowParams p;
        p.id = *util::parseUuid("0f1e2d3c-4b5a-4968-8776-a5b4c3d2e1f0");
        p.label = "gpu-copy";
        p.groupHint = "gpu:Video";
        p.width = 1280;
        p.height = 720;
        p.rateNumerator = 50;
        p.rateDenominator = 1;
        mxlbridge::VideoWriter writer(domain, p, 1);
        auto status = std::make_shared<mxlbridge::GpuCopyStatus>();
        writer.enableGpuCopy(*mxlbridge::parseGpuSelector("auto"), "ch0", status, {});

        // The setup runs on its own thread: it ends unavailable here (no
        // libmxl-gpu, no CUDA), idle on a host with a GPU and the library.
        auto const until = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < until && (status->get().state == "starting"))
        {
            std::this_thread::sleep_for(10ms);
        }
        auto const v = status->get();
        CHECK(v.state != "starting");
        CHECK(v.state != "error");
        std::string why;
        if (!mxlbridge::GpuCopy::libraryAvailable(&why))
        {
            CHECK(v.state == "unavailable");
            CHECK(v.reason == why);
        }

        std::size_t const size = util::v210RowBytes(1280) * 720;
        std::vector<std::uint8_t> frame(size);
        for (std::size_t i = 0; i < size; ++i)
        {
            frame[i] = static_cast<std::uint8_t>(i * 7);
        }
        mxlRational const rate{50, 1};
        auto const index = ::mxlGetCurrentIndex(&rate);
        REQUIRE(writer.writeFrame(index, frame.data(), frame.size()) == MXL_STATUS_OK);
        REQUIRE(writer.writeInvalid(index + 1) == MXL_STATUS_OK);

        mxlFlowReader reader = nullptr;
        REQUIRE(::mxlCreateFlowReader(domain.instance(), p.id.toString().c_str(), "", &reader) == MXL_STATUS_OK);
        mxlGrainInfo info{};
        std::uint8_t* payload = nullptr;
        REQUIRE(::mxlFlowReaderGetGrainNonBlocking(reader, index, &info, &payload) == MXL_STATUS_OK);
        CHECK(info.grainSize == size);
        CHECK(info.validSlices == info.totalSlices);
        CHECK(std::equal(frame.begin(), frame.end(), payload));
        REQUIRE(::mxlFlowReaderGetGrainNonBlocking(reader, index + 1, &info, &payload) == MXL_STATUS_OK);
        CHECK((info.flags & MXL_GRAIN_FLAG_INVALID) != 0);
        ::mxlReleaseFlowReader(domain.instance(), reader);
    }
    fs::remove_all(path);
}

TEST_CASE("GpuCopy: GPU_FLOWS=off starts nothing")
{
    auto status = std::make_shared<mxlbridge::GpuCopyStatus>();
    mxlbridge::GpuCopy copy(*mxlbridge::parseGpuSelector("off"), "/nonexistent", "0f1e2d3c-4b5a-4968-8776-a5b4c3d2e1f0", 1000, mxlRational{50, 1}, "ch0",
        status, {});
    CHECK(status->get().state == "off");
    copy.beforeHostCommit(1, nullptr, 0);
    copy.afterHostCommit(1);
    copy.heartbeatOnly();
    CHECK(status->get().uploads == 0);
}
