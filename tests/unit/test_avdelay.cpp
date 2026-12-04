// SPDX-License-Identifier: MIT
// A/V sync delays (channel/avdelay.hpp, SPECIFICATION §3.11): rounding of the
// video delay to whole frames with its excess on the audio, interlaced modes,
// the ring capacity checks and the API body.
#include <string>
#include <variant>

#include <doctest/doctest.h>

#include "channel/avdelay.hpp"
#include "config/config.hpp"

using namespace mxldl;
using channel::AvApplied;
using channel::AvCapacity;
using channel::AvDelayMs;

namespace
{
    constexpr mxlRational k50{50, 1};
    constexpr mxlRational k25{25, 1};
    constexpr mxlRational k5994{60000, 1001};
    constexpr mxlRational k2997{30000, 1001};

    AvDelayMs parsedOk(std::string const& body, AvDelayMs current = {})
    {
        auto const r = channel::parseAvDelayBody(body, current);
        REQUIRE(std::holds_alternative<AvDelayMs>(r));
        return std::get<AvDelayMs>(r);
    }

    std::string parsedError(std::string const& body)
    {
        auto const r = channel::parseAvDelayBody(body, {});
        REQUIRE(std::holds_alternative<std::string>(r));
        return std::get<std::string>(r);
    }
}

TEST_CASE("A/V delay rounding: video up to whole frames, the excess added to the audio (contract example 50p)")
{
    // 50p: video 30 ms → 2 frames (40 ms), audio 0 + 10 ms.
    auto a = channel::computeAvDelay({30.0, 0.0}, k50, false);
    CHECK(a.videoFrames == 2);
    CHECK(a.videoGrains == 2);
    CHECK(a.videoMs == 40.0);
    CHECK(a.audioSamples == 480);
    CHECK(a.audioMs == 10.0);

    // Both 0: today's behaviour exactly.
    CHECK(channel::computeAvDelay({0.0, 0.0}, k50, false) == AvApplied{});

    // An exact multiple stays that many frames, no excess.
    a = channel::computeAvDelay({40.0, 0.0}, k50, false);
    CHECK(a.videoFrames == 2);
    CHECK(a.audioSamples == 0);

    // Audio only: no video frames, the audio as asked.
    a = channel::computeAvDelay({0.0, 40.0}, k50, false);
    CHECK(a.videoFrames == 0);
    CHECK(a.audioSamples == 1920);
    CHECK(a.audioMs == 40.0);

    // Both: the difference (video - audio) stays exact: 30 - 25 = 5 ms.
    a = channel::computeAvDelay({30.0, 25.0}, k50, false);
    CHECK(a.videoMs - a.audioMs == doctest::Approx(5.0));
    CHECK(a.audioSamples == 1680); // 35 ms

    // 1 ms of video is a whole frame: 19 ms more audio.
    a = channel::computeAvDelay({1.0, 0.0}, k50, false);
    CHECK(a.videoFrames == 1);
    CHECK(a.audioSamples == 912);

    // The largest delay.
    a = channel::computeAvDelay({1000.0, 1000.0}, k50, false);
    CHECK(a.videoFrames == 50);
    CHECK(a.audioSamples == 48000);
}

TEST_CASE("A/V delay rounding at fractional rates: to the nearest sample")
{
    // 59.94p: a frame is 16.683 ms; 30 ms → 2 frames (33.367 ms), audio
    // 3.367 ms = 161.6 → 162 samples.
    auto a = channel::computeAvDelay({30.0, 0.0}, k5994, false);
    CHECK(a.videoFrames == 2);
    CHECK(a.videoMs == doctest::Approx(33.3667).epsilon(1e-4));
    CHECK(a.audioSamples == 162);
    // 29.97: 30 ms → 1 frame (33.367 ms).
    a = channel::computeAvDelay({30.0, 0.0}, k2997, false);
    CHECK(a.videoFrames == 1);
    CHECK(a.audioSamples == 162);
    // The difference stays within half a sample of what was asked.
    a = channel::computeAvDelay({100.0, 20.0}, k5994, false);
    CHECK(a.videoMs - a.audioMs == doctest::Approx(80.0).epsilon(0.0002));
}

TEST_CASE("A/V delay rounding, interlaced: whole frames, both fields shifted (two grains per frame)")
{
    // 1080i50 / PAL: frame rate 25, a frame is 40 ms. 30 ms → 1 frame = 2
    // field grains (not 2 fields of 20 ms each moved separately).
    auto a = channel::computeAvDelay({30.0, 0.0}, k25, true);
    CHECK(a.videoFrames == 1);
    CHECK(a.videoGrains == 2);
    CHECK(a.videoMs == 40.0);
    CHECK(a.audioSamples == 480);
    // 20 ms (one field) still rounds to a whole frame.
    a = channel::computeAvDelay({20.0, 0.0}, k25, true);
    CHECK(a.videoFrames == 1);
    CHECK(a.videoGrains == 2);
    CHECK(a.audioMs == 20.0);
    // NTSC: frame rate 29.97.
    a = channel::computeAvDelay({50.0, 0.0}, k2997, true);
    CHECK(a.videoFrames == 2);
    CHECK(a.videoGrains == 4);
}

TEST_CASE("A/V delay limits: 0..1000 ms, rings of an input (ahead) and of an output (behind)")
{
    AvCapacity unknown; // flows not open: only the range
    CHECK(std::holds_alternative<AvApplied>(channel::fitAvDelay({1000.0, 1000.0}, unknown)));
    CHECK(std::holds_alternative<std::string>(channel::fitAvDelay({1000.5, 0.0}, unknown)));
    CHECK(std::holds_alternative<std::string>(channel::fitAvDelay({0.0, -1.0}, unknown)));

    // Input, 200 ms history at 50p: 10 grains, 8 readable; at most 4 ahead.
    AvCapacity in;
    in.known = true;
    in.frameRate = k50;
    in.videoGrainCount = 10;
    in.audioBufferLength = 19200; // 2 × 200 ms
    CHECK(std::holds_alternative<AvApplied>(channel::fitAvDelay({80.0, 0.0}, in)));
    auto err = channel::fitAvDelay({81.0, 0.0}, in);
    REQUIRE(std::holds_alternative<std::string>(err));
    CHECK(std::get<std::string>(err).find("at most 80 ms") != std::string::npos);
    // Audio: a quarter of the ring (half of the readable half), 100 ms.
    CHECK(std::holds_alternative<AvApplied>(channel::fitAvDelay({0.0, 100.0}, in)));
    CHECK(std::holds_alternative<std::string>(channel::fitAvDelay({0.0, 101.0}, in)));
    // The video's excess counts for the audio: 70 ms video = 80 ms, +10 ms
    // audio; 95 ms audio + 10 > 100.
    CHECK(std::holds_alternative<std::string>(channel::fitAvDelay({70.0, 95.0}, in)));
    // Interlaced (field grains): 10 grains → 4 → 2 frames.
    in.frameRate = k25;
    in.interlaced = true;
    CHECK(std::holds_alternative<AvApplied>(channel::fitAvDelay({80.0, 0.0}, in)));
    CHECK(std::holds_alternative<std::string>(channel::fitAvDelay({81.0, 0.0}, in)));
    // No video flow: no video limit.
    in.videoGrainCount = 0;
    CHECK(std::holds_alternative<AvApplied>(channel::fitAvDelay({1000.0, 0.0}, AvCapacity{true, false, k50, false, 0, 0})));

    // Output, 200 ms at 50p, preroll 3, read offset 0: 10 - 3 - 3 = 4 frames.
    AvCapacity out;
    out.known = true;
    out.output = true;
    out.frameRate = k50;
    out.videoGrainCount = 10;
    out.audioBufferLength = 19200;
    out.prerollFrames = 3;
    out.maxSamplesPerFrame = 960;
    CHECK(std::holds_alternative<AvApplied>(channel::fitAvDelay({80.0, 0.0}, out)));
    CHECK(std::holds_alternative<std::string>(channel::fitAvDelay({81.0, 0.0}, out)));
    // Audio: 9600 readable - 4 blocks = 5760 samples = 120 ms.
    CHECK(std::holds_alternative<AvApplied>(channel::fitAvDelay({0.0, 120.0}, out)));
    CHECK(std::holds_alternative<std::string>(channel::fitAvDelay({0.0, 121.0}, out)));
    // A read offset takes its part.
    out.readOffsetFrames = 2;
    CHECK(std::holds_alternative<std::string>(channel::fitAvDelay({60.0, 0.0}, out)));
    CHECK(std::holds_alternative<AvApplied>(channel::fitAvDelay({40.0, 0.0}, out)));
}

TEST_CASE("A/V delay control: pending until applied, error keeps what is in effect, a new capacity applies again")
{
    channel::AvDelayControl c({10.0, 20.0});
    CHECK(c.requested() == AvDelayMs{10.0, 20.0});
    CHECK(c.view().state == "pending");
    auto [req, gen] = c.take();
    c.markApplied(gen, channel::computeAvDelay(req, k50, false));
    CHECK(c.view().state == "ok");
    CHECK(c.view().applied.videoFrames == 1);

    c.request({500.0, 0.0});
    CHECK(c.view().state == "pending");
    auto const gen2 = c.take().second;
    CHECK(gen2 != gen);
    c.markFailed(gen2, "too deep", c.view().applied);
    auto const v = c.view();
    CHECK(v.state == "error");
    REQUIRE(v.error.has_value());
    CHECK(*v.error == "too deep");
    CHECK(v.applied.videoFrames == 1);

    c.setCapacity(AvCapacity{});
    CHECK(c.generation() != gen2);
    CHECK(c.view().state == "pending");
}

TEST_CASE("PUT /api/v1/av body: numbers 0..1000, a key left out keeps the current value")
{
    auto ms = parsedOk(R"({"video_delay_ms": 0, "audio_delay_ms": 40})");
    CHECK(ms == AvDelayMs{0.0, 40.0});
    ms = parsedOk(R"({"audio_delay_ms": 12.5})", {30.0, 0.0});
    CHECK(ms == AvDelayMs{30.0, 12.5});
    ms = parsedOk(R"({"video_delay_ms": 1000, "audio_delay_ms": null})", {0.0, 7.0});
    CHECK(ms == AvDelayMs{1000.0, 7.0});

    CHECK(parsedError("not json").find("invalid JSON") != std::string::npos);
    CHECK(parsedError("[1, 2]").find("object") != std::string::npos);
    CHECK(parsedError("{}").find("video_delay_ms") != std::string::npos);
    CHECK(parsedError(R"({"video_delay_ms": -1})").find("0 to 1000") != std::string::npos);
    CHECK(parsedError(R"({"audio_delay_ms": 1001})").find("audio_delay_ms") != std::string::npos);
    CHECK(parsedError(R"({"video_delay_ms": "40"})").find("number") != std::string::npos);
}

TEST_CASE("A/V API helpers: channel ids percent-decoded, numbers without needless decimals")
{
    CHECK(channel::percentDecode("SDI%20in%202") == "SDI in 2");
    CHECK(channel::percentDecode("ch1") == "ch1");
    CHECK(channel::percentDecode("a%2Fb%zz%2") == "a/b%zz%2");
    CHECK(channel::avNumber(40.0) == "40");
    CHECK(channel::avNumber(0.0) == "0");
    CHECK(channel::avNumber(33.3666667) == "33.367");
    CHECK(channel::avNumber(12.5) == "12.5");
}

TEST_CASE("config: CHx_AV_VIDEO_DELAY_MS / CHx_AV_AUDIO_DELAY_MS; a change of only these is no restart")
{
    config::ChannelConfig a;
    a.avVideoDelayMs = 40.0;
    auto b = a;
    b.avAudioDelayMs = 20.0;
    CHECK_FALSE(a == b);
    CHECK(a.sameExceptAvDelay(b));
    b.readOffsetGrains = 1;
    CHECK_FALSE(a.sameExceptAvDelay(b));
}
