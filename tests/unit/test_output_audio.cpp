// SPDX-License-Identifier: MIT
// Output audio from several flows (SPECIFICATION.md §3.4.1): N audio
// receivers per output, the IS-08 channel map, its persistence.
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <unistd.h>

#include <doctest/doctest.h>

#include "config/config.hpp"
#include "nmos/route_state.hpp"
#include "nmos/routing.hpp"
#include "util/audioconv.hpp"

using namespace mxldl;
namespace fs = std::filesystem;

namespace
{
    constexpr char const* kNil = "00000000-0000-0000-0000-000000000000";

    std::map<std::string, std::string> baseVars()
    {
        return {
            {"MXL_DECKLINK_CARD_ID", "0xa1b2c3d4"},
            {"CH0_DIRECTION", "input"},
            {"CH0_SUBDEVICE_INDEX", "0"},
            {"CH0_VIDEO_MODE", "HD1080p50"},
            {"CH0_MXL_VIDEO_FLOW_ID", "5fbec3b1-1b0f-417d-9059-8b94a47197ed"},
            {"CH0_AF0_FLOW_ID", "b3bb5be7-9fe9-4324-a5bb-4c70e1084449"},
            {"CH0_AF0_CHANNEL_COUNT", "2"},
            {"CH0_AF0_MAP", "0,1"},
            {"CH1_DIRECTION", "output"},
            {"CH1_SUBDEVICE_INDEX", "1"},
            {"CH1_VIDEO_MODE", "HD1080p50"},
            {"CH1_AUDIO_CHANNEL_COUNT", "16"},
            {"CH1_MXL_VIDEO_FLOW_ID", kNil},
            {"CH1_AF0_FLOW_ID", kNil},
            {"CH1_AF0_CHANNEL_COUNT", "16"},
            {"CH1_AF0_MAP", "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15"},
        };
    }

    config::Config load(std::map<std::string, std::string> vars)
    {
        return config::loadConfig([vars = std::move(vars)](std::string const& name) -> std::optional<std::string> {
            auto const it = vars.find(name);
            return it == vars.end() ? std::nullopt : std::optional<std::string>(it->second);
        });
    }

    config::ChannelConfig const& output(config::Config const& cfg)
    {
        return cfg.channels.at(1);
    }
}

TEST_CASE("OUTPUT_AUDIO_FLOWS: every output gets N audio receivers, the first from CHx_AF0")
{
    auto const cfg = load(baseVars());
    CHECK(cfg.outputAudioFlows == 8);
    auto const& out = output(cfg);
    REQUIRE(out.audioFlows.size() == 8);
    CHECK_FALSE(out.audioFlows[0].implicitSlot);
    CHECK(out.audioFlows[0].channelCount == 16);
    for (std::size_t n = 1; n < 8; ++n)
    {
        CHECK(out.audioFlows[n].index == static_cast<int>(n));
        CHECK(out.audioFlows[n].implicitSlot);
        CHECK(out.audioFlows[n].flowId.isNil());
        CHECK(out.audioFlows[n].deckLinkChannels.empty());
    }
    CHECK(cfg.channels.at(0).audioFlows.size() == 1); // inputs unchanged

    auto vars = baseVars();
    vars["OUTPUT_AUDIO_FLOWS"] = "1";
    CHECK(output(load(vars)).audioFlows.size() == 1);
    vars["OUTPUT_AUDIO_FLOWS"] = "16";
    CHECK(output(load(vars)).audioFlows.size() == 16);
    vars["OUTPUT_AUDIO_FLOWS"] = "0";
    CHECK_THROWS_AS(load(vars), config::ConfigError);
    vars["OUTPUT_AUDIO_FLOWS"] = "17";
    CHECK_THROWS_AS(load(vars), config::ConfigError);

    // Legacy CHx_AFn on an output: kept, and counted.
    vars = baseVars();
    vars["OUTPUT_AUDIO_FLOWS"] = "2";
    vars["CH1_AF0_CHANNEL_COUNT"] = "2";
    vars["CH1_AF0_MAP"] = "0,1";
    vars["CH1_AF1_FLOW_ID"] = kNil;
    vars["CH1_AF1_CHANNEL_COUNT"] = "2";
    vars["CH1_AF1_MAP"] = "2,3";
    vars["CH1_AF2_FLOW_ID"] = kNil;
    vars["CH1_AF2_CHANNEL_COUNT"] = "1";
    vars["CH1_AF2_MAP"] = "5";
    auto const legacy = load(vars);
    REQUIRE(output(legacy).audioFlows.size() == 3);
    auto const map = config::effectiveAudioMap(output(legacy));
    REQUIRE(map.size() == 16);
    CHECK(map[0] == config::AudioRoute{0, 0});
    CHECK(map[3] == config::AudioRoute{1, 1});
    CHECK_FALSE(map[4].routed());
    CHECK(map[5] == config::AudioRoute{2, 0});
}

TEST_CASE("the default channel map is the CHx_AF0 routing matrix: identity from receiver 1")
{
    auto const map = config::effectiveAudioMap(output(load(baseVars())));
    REQUIRE(map.size() == 16);
    for (int k = 0; k < 16; ++k)
    {
        CHECK(map[static_cast<std::size_t>(k)] == config::AudioRoute{0, k});
    }
}

TEST_CASE("an output's channel map and receiver routes apply live; other changes restart")
{
    auto const cfg = load(baseVars());
    auto a = output(cfg);
    auto b = a;
    b.audioFlows[3].flowId = *util::parseUuid("7c1f0a7e-3d4b-4f52-9a61-2b8c9d0e1f23");
    b.audioFlows[3].readerDomainPath = "/Volumes/mxl/other";
    b.audioMap = std::vector<config::AudioRoute>(16);
    b.avAudioDelayMs = 20;
    CHECK(a.sameExceptLive(b));
    b.videoFlowId = *util::parseUuid("7c1f0a7e-3d4b-4f52-9a61-2b8c9d0e1f24");
    CHECK_FALSE(a.sameExceptLive(b));
    b = a;
    b.audioChannelCount = 8;
    CHECK_FALSE(a.sameExceptLive(b));
    b = a;
    b.audioFlows.pop_back();
    CHECK_FALSE(a.sameExceptLive(b));

    auto in = cfg.channels.at(0);
    auto in2 = in;
    in2.audioFlows[0].flowId = *util::parseUuid("7c1f0a7e-3d4b-4f52-9a61-2b8c9d0e1f25");
    CHECK_FALSE(in.sameExceptLive(in2)); // inputs restart
}

TEST_CASE("IS-08: one input per audio receiver, an activation over two inputs maps their channels")
{
    auto const cfg = load(baseVars());
    auto const legs = nmosroute::enumerateLegs(cfg, 0xa1b2c3d4);
    int receivers = 0;
    for (auto const& leg : legs)
    {
        receivers += (!leg.sender && leg.kind == nmosroute::LegKind::Audio && leg.channelIndex == 1) ? 1 : 0;
    }
    CHECK(receivers == 8);

    CHECK(nmosroute::channelMapInputId(1, 0) == "ch1-audio-1");
    CHECK(nmosroute::channelMapInputId(1, 7) == "ch1-audio-8");
    CHECK(nmosroute::channelMapOutputId(1) == "ch1");
    CHECK(nmosroute::parseChannelMapInputId("ch1-audio-2") == std::make_pair(1, 1));
    CHECK_FALSE(nmosroute::parseChannelMapInputId("ch1-audio-0"));
    CHECK_FALSE(nmosroute::parseChannelMapInputId("ch1"));
    CHECK_FALSE(nmosroute::parseChannelMapInputId("chx-audio-1"));

    auto ch = output(cfg);
    // Default (never activated): identity from input 1.
    auto const before = nmosroute::channelMapOf(ch);
    REQUIRE(before.size() == 16);
    CHECK(before[5] == nmosroute::ChannelMapEntry{"ch1-audio-1", 5});

    // out 0–1 ← in1 0–1, out 2 ← in2 3, out 3 ← in2 3, the rest unrouted.
    nmosroute::ChannelMap map(16);
    map[0] = nmosroute::ChannelMapEntry{"ch1-audio-1", 0};
    map[1] = nmosroute::ChannelMapEntry{"ch1-audio-1", 1};
    map[2] = nmosroute::ChannelMapEntry{"ch1-audio-2", 3};
    map[3] = nmosroute::ChannelMapEntry{"ch1-audio-2", 3};
    CHECK_FALSE(nmosroute::applyChannelMap(ch, map).has_value());
    CHECK(nmosroute::channelMapOf(ch) == map);
    auto const routes = config::effectiveAudioMap(ch);
    CHECK(routes[2] == config::AudioRoute{1, 3});
    CHECK(routes[3] == config::AudioRoute{1, 3});
    CHECK_FALSE(routes[4].routed());

    // An input of another output plays silence; a wrong size is refused.
    nmosroute::ChannelMap foreign(16);
    foreign[0] = nmosroute::ChannelMapEntry{"ch0-audio-1", 0};
    CHECK_FALSE(nmosroute::applyChannelMap(ch, foreign).has_value());
    CHECK_FALSE(config::effectiveAudioMap(ch)[0].routed());
    CHECK(nmosroute::applyChannelMap(ch, nmosroute::ChannelMap(8)).has_value());
    auto in = cfg.channels.at(0);
    CHECK(nmosroute::applyChannelMap(in, map).has_value());
}

TEST_CASE("IS-05 connects an audio receiver that had no CHx_AFn at start")
{
    auto const cfg = load(baseVars());
    auto const legs = nmosroute::enumerateLegs(cfg, 0xa1b2c3d4);
    nmosroute::Leg const* fourth = nullptr;
    for (auto const& leg : legs)
    {
        if (!leg.sender && leg.kind == nmosroute::LegKind::Audio && leg.audioIndex == 3)
        {
            fourth = &leg;
        }
    }
    REQUIRE(fourth != nullptr);
    CHECK(fourth->initialFlowId == kNil);

    auto const dir = fs::temp_directory_path() / ("mxldl-oa-dom-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    std::vector<nmosroute::DomainBinding> domains{{"11111111-1111-4111-8111-111111111111", dir.string()}};
    auto channels = cfg.channels;
    nmosroute::Activation act;
    act.legId = fourth->id;
    act.masterEnable = true;
    act.domainId = domains[0].id;
    act.flowId = "7c1f0a7e-3d4b-4f52-9a61-2b8c9d0e1f23";
    CHECK_FALSE(nmosroute::applyActivation(channels, legs, act, domains, "/somewhere/else").has_value());
    CHECK(channels[1].audioFlows[3].flowId.toString() == "7c1f0a7e-3d4b-4f52-9a61-2b8c9d0e1f23");
    CHECK(channels[1].audioFlows[3].readerDomainPath == dir.string());
    CHECK(output(cfg).sameExceptLive(channels[1])); // applied live
    fs::remove_all(dir);
}

TEST_CASE("the active channel map is saved next to the connections and read back")
{
    auto const dir = fs::temp_directory_path() / ("mxldl-oa-state-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    auto const path = (dir / "state" / "connections.json").string();
    nmosroute::ChannelMap map(4);
    map[0] = nmosroute::ChannelMapEntry{"ch1-audio-1", 0};
    map[2] = nmosroute::ChannelMapEntry{"ch1-audio-2", 3};
    {
        nmosroute::RouteState state(path);
        state.load();
        CHECK(state.saveChannelMap("ch1", map));
        nmosroute::SavedActivation a;
        a.legId = "5fbec3b1-1b0f-417d-9059-8b94a47197ed";
        a.masterEnable = true;
        CHECK(state.save(a));
    }
    nmosroute::RouteState again(path);
    again.load();
    auto const maps = again.channelMaps();
    REQUIRE(maps.count("ch1") == 1);
    CHECK(maps.at("ch1") == map);
    CHECK(again.all().size() == 1);
    fs::remove_all(dir);
}

TEST_CASE("a web configuration change keeps the IS-05 routes of implicit receivers and the channel map")
{
    auto const cfg = load(baseVars());
    auto running = cfg.channels;
    running[1].audioFlows[2].flowId = *util::parseUuid("7c1f0a7e-3d4b-4f52-9a61-2b8c9d0e1f23");
    running[1].audioFlows[2].readerDomainPath = "/Volumes/mxl/other";
    running[1].audioMap = std::vector<config::AudioRoute>(16, config::AudioRoute{2, 0});
    auto next = cfg.channels;
    next[1].label = "renamed";
    config::keepRuntimeRoutes(next, running);
    CHECK(next[1].audioFlows[2].flowId == running[1].audioFlows[2].flowId);
    CHECK(next[1].audioFlows[2].readerDomainPath == "/Volumes/mxl/other");
    CHECK(next[1].audioMap == running[1].audioMap);
}

TEST_CASE("routed interleave: one flow channel on several DeckLink channels, past its count silent")
{
    std::vector<float> storage = {0.5f, -0.5f}; // 1 frame × 2 flow channels
    mxlWrappedMultiBufferSlice s{};
    s.count = 2;
    s.stride = sizeof(float);
    s.base.fragments[0].pointer = storage.data();
    s.base.fragments[0].size = sizeof(float);
    std::vector<std::int32_t> dst(5, 7);
    int const sourceOf[] = {1, -1, 1, 0, 9};
    util::interleaveFloatToInt32Routed(s, 1, sourceOf, dst.data());
    CHECK(dst[0] == -1073741824);
    CHECK(dst[1] == 7); // not from this flow: untouched
    CHECK(dst[2] == -1073741824);
    CHECK(dst[3] == 1073741824);
    CHECK(dst[4] == 0);
}
