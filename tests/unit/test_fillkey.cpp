// SPDX-License-Identifier: MIT
// Fill+key input (SPECIFICATION.md §3.3): configuration, the key and
// un-premultiply kernels, the pairing of fill and key frames, and a fill+key
// channel on the mock card writing a video/v210a flow.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include <doctest/doctest.h>
#include <mxl/flow.h>
#include <mxl/mxl.h>

#include "channel/fillkey_pairer.hpp"
#include "channel/input_channel.hpp"
#include "config/config.hpp"
#include "decklink/device.hpp"
#include "mxlbridge/domain.hpp"
#include "mxlbridge/videowriter.hpp"
#include "ops/metrics.hpp"
#include "util/fillkey.hpp"
#include "util/logging.hpp"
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

    std::map<std::string, std::string> fillKeyEnv()
    {
        return {
            {"MXL_DECKLINK_CARD_ID", "0xa1b2c3d4"},
            {"CH0_DIRECTION", "input"},
            {"CH0_SUBDEVICE_INDEX", "0"},
            {"CH0_KEY_SUBDEVICE_INDEX", "1"},
            {"CH0_AUDIO_ENABLE", "false"},
            {"CH0_MXL_VIDEO_FLOW_ID", "5fbec3b1-1b0f-417d-9059-8b94a47197ed"},
        };
    }

    std::string configError(std::map<std::string, std::string> const& vars)
    {
        try
        {
            config::loadConfig(envOf(vars));
        }
        catch (config::ConfigError const& e)
        {
            return e.what();
        }
        return {};
    }

    /// One v210 row from components Cb Y Cr Y ... (width × 2 of them).
    std::vector<std::uint8_t> packRow(std::vector<std::uint16_t> const& comps)
    {
        std::uint32_t const width = static_cast<std::uint32_t>(comps.size() / 2);
        std::vector<std::uint8_t> row(util::v210RowBytes(width), 0);
        for (std::size_t c = 0, w = 0; c < comps.size(); c += 3, ++w)
        {
            std::uint32_t word = 0;
            for (std::size_t i = 0; i < 3 && c + i < comps.size(); ++i)
            {
                word |= static_cast<std::uint32_t>(comps[c + i] & 0x3ffU) << (10 * i);
            }
            std::memcpy(row.data() + w * 4, &word, 4);
        }
        return row;
    }

    std::vector<std::uint16_t> unpackRow(std::vector<std::uint8_t> const& row, std::uint32_t width)
    {
        std::vector<std::uint16_t> comps(static_cast<std::size_t>(width) * 2);
        for (std::size_t c = 0; c < comps.size(); ++c)
        {
            std::uint32_t word = 0;
            std::memcpy(&word, row.data() + (c / 3) * 4, 4);
            comps[c] = static_cast<std::uint16_t>((word >> (10 * (c % 3))) & 0x3ffU);
        }
        return comps;
    }

    /// The reference in double: straight = offset + (premultiplied − offset) / α.
    double reference(double sample, double alpha, double offset)
    {
        if (alpha <= 0.0)
        {
            return offset;
        }
        return std::clamp(offset + (sample - offset) / alpha, 4.0, 1019.0);
    }
}

// --- configuration --------------------------------------------------------

TEST_CASE("fill+key config: CHx_KEY_SUBDEVICE_INDEX makes a v210a input, KEY_PREMULTIPLIED defaults to true")
{
    auto const cfg = config::loadConfig(envOf(fillKeyEnv()));
    REQUIRE(cfg.channels.size() == 1);
    auto const& ch = cfg.channels[0];
    CHECK(ch.isFillKey());
    CHECK(ch.keySubdeviceIndex == 1);
    CHECK(ch.keyPremultiplied);
    CHECK_FALSE(ch.keyStraighten);
    CHECK(ch.isPremultipliedFlow());
    CHECK_FALSE(ch.unpremultipliesFill());
    CHECK(ch.pixelFormat == config::PixelFormat::YUV10);

    auto vars = fillKeyEnv();
    vars["CH0_KEY_PREMULTIPLIED"] = "false";
    vars["CH0_PIXEL_FORMAT"] = "10BitYUVA";
    auto const cfg2 = config::loadConfig(envOf(vars));
    CHECK_FALSE(cfg2.channels[0].keyPremultiplied);
    CHECK(cfg2.channels[0].isFillKey());
    CHECK_FALSE(cfg2.channels[0].isPremultipliedFlow());
    CHECK_FALSE(cfg2.channels[0].unpremultipliesFill());
}

TEST_CASE("fill+key config: KEY_STRAIGHTEN un-premultiplies a premultiplied fill into a straight flow")
{
    auto vars = fillKeyEnv();
    vars["CH0_KEY_STRAIGHTEN"] = "true";
    auto const cfg = config::loadConfig(envOf(vars));
    CHECK(cfg.channels[0].keyStraighten);
    CHECK(cfg.channels[0].unpremultipliesFill());
    CHECK_FALSE(cfg.channels[0].isPremultipliedFlow());

    // A straight fill has nothing to straighten.
    vars["CH0_KEY_PREMULTIPLIED"] = "false";
    auto const cfg2 = config::loadConfig(envOf(vars));
    CHECK_FALSE(cfg2.channels[0].unpremultipliesFill());
    CHECK_FALSE(cfg2.channels[0].isPremultipliedFlow());

    // Accepted on a channel without a key; nothing is premultiplied there.
    vars["CH0_KEY_SUBDEVICE_INDEX"] = "";
    vars["CH0_KEY_PREMULTIPLIED"] = "true";
    auto const cfg3 = config::loadConfig(envOf(vars));
    CHECK_FALSE(cfg3.channels[0].isPremultipliedFlow());
    CHECK_FALSE(cfg3.channels[0].unpremultipliesFill());

    vars["CH0_KEY_STRAIGHTEN"] = "sometimes";
    CHECK_THROWS(config::loadConfig(envOf(vars)));
}

TEST_CASE("fill+key config: an empty CHx_KEY_SUBDEVICE_INDEX is no key; KEY_PREMULTIPLIED is accepted on any channel")
{
    auto vars = fillKeyEnv();
    vars["CH0_KEY_SUBDEVICE_INDEX"] = "";
    vars["CH0_KEY_PREMULTIPLIED"] = "true";
    vars["CH1_DIRECTION"] = "output";
    vars["CH1_SUBDEVICE_INDEX"] = "2";
    vars["CH1_VIDEO_MODE"] = "HD1080p50";
    vars["CH1_AUDIO_ENABLE"] = "false";
    vars["CH1_MXL_VIDEO_FLOW_ID"] = "00000000-0000-0000-0000-000000000000";
    vars["CH1_KEY_PREMULTIPLIED"] = "false";
    auto const cfg = config::loadConfig(envOf(vars));
    REQUIRE(cfg.channels.size() == 2);
    CHECK_FALSE(cfg.channels[0].isFillKey());
    CHECK_FALSE(cfg.channels[1].isFillKey());
    CHECK_FALSE(cfg.channels[1].keyPremultiplied);
}

TEST_CASE("fill+key config errors")
{
    SUBCASE("a key sub-device on an output")
    {
        auto vars = fillKeyEnv();
        vars["CH0_DIRECTION"] = "output";
        vars["CH0_VIDEO_MODE"] = "HD1080p50";
        CHECK(configError(vars).find("CH0_KEY_SUBDEVICE_INDEX: only input channels") != std::string::npos);
    }
    SUBCASE("10BitYUVA on an input without a key sub-device")
    {
        auto vars = fillKeyEnv();
        vars.erase("CH0_KEY_SUBDEVICE_INDEX");
        vars["CH0_PIXEL_FORMAT"] = "10BitYUVA";
        CHECK(configError(vars).find("CH0_PIXEL_FORMAT: 10BitYUVA on an input needs CH0_KEY_SUBDEVICE_INDEX") != std::string::npos);
    }
    SUBCASE("8-bit fill+key")
    {
        auto vars = fillKeyEnv();
        vars["CH0_PIXEL_FORMAT"] = "8BitYUV";
        vars["CH0_ALLOW_FORMAT_CONVERSION"] = "true";
        CHECK(configError(vars).find("10-bit YUV on both ports") != std::string::npos);
    }
    SUBCASE("out of range / not a number / not a boolean")
    {
        auto vars = fillKeyEnv();
        vars["CH0_KEY_SUBDEVICE_INDEX"] = "8";
        CHECK(configError(vars).find("out of range") != std::string::npos);
        vars["CH0_KEY_SUBDEVICE_INDEX"] = "x";
        CHECK(configError(vars).find("not an integer") != std::string::npos);
        vars["CH0_KEY_SUBDEVICE_INDEX"] = "1";
        vars["CH0_KEY_PREMULTIPLIED"] = "maybe";
        CHECK(configError(vars).find("not a boolean") != std::string::npos);
    }
    SUBCASE("the key is the channel's own sub-device")
    {
        auto vars = fillKeyEnv();
        vars["CH0_KEY_SUBDEVICE_INDEX"] = "0";
        CHECK(configError(vars).find("must differ from the channel's own sub-device") != std::string::npos);
    }
    SUBCASE("the key sub-device is another input's")
    {
        auto vars = fillKeyEnv();
        vars["CH1_DIRECTION"] = "input";
        vars["CH1_SUBDEVICE_INDEX"] = "1";
        vars["CH1_AUDIO_ENABLE"] = "false";
        vars["CH1_MXL_VIDEO_FLOW_ID"] = "6fbec3b1-1b0f-417d-9059-8b94a47197ed";
        CHECK(configError(vars).find("sub-device 1 is also used by channel 1 (input)") != std::string::npos);
    }
    SUBCASE("the key sub-device is an output's")
    {
        auto vars = fillKeyEnv();
        vars["CH1_DIRECTION"] = "output";
        vars["CH1_SUBDEVICE_INDEX"] = "1";
        vars["CH1_VIDEO_MODE"] = "HD1080p50";
        vars["CH1_AUDIO_ENABLE"] = "false";
        vars["CH1_MXL_VIDEO_FLOW_ID"] = "00000000-0000-0000-0000-000000000000";
        CHECK(configError(vars).find("sub-device 1 is also used by channel 1 (output)") != std::string::npos);
    }
    SUBCASE("the key sub-device is another channel's key")
    {
        auto vars = fillKeyEnv();
        vars["CH1_DIRECTION"] = "input";
        vars["CH1_SUBDEVICE_INDEX"] = "2";
        vars["CH1_KEY_SUBDEVICE_INDEX"] = "1";
        vars["CH1_AUDIO_ENABLE"] = "false";
        vars["CH1_MXL_VIDEO_FLOW_ID"] = "6fbec3b1-1b0f-417d-9059-8b94a47197ed";
        CHECK(configError(vars).find("is also the key of channel") != std::string::npos);
    }
    SUBCASE("a channel on our key sub-device in the other direction")
    {
        auto vars = fillKeyEnv();
        vars["CH1_DIRECTION"] = "input";
        vars["CH1_SUBDEVICE_INDEX"] = "2";
        vars["CH1_KEY_SUBDEVICE_INDEX"] = "0"; // the fill of channel 0
        vars["CH1_AUDIO_ENABLE"] = "false";
        vars["CH1_MXL_VIDEO_FLOW_ID"] = "6fbec3b1-1b0f-417d-9059-8b94a47197ed";
        CHECK(configError(vars).find("CH1_KEY_SUBDEVICE_INDEX: sub-device 0 is also used by channel 0") != std::string::npos);
    }
}

// --- kernels ---------------------------------------------------------------

TEST_CASE("un-premultiply: one sample at α = 1, 0, 1/2 and clamping")
{
    // α = 1 (key 940): unchanged.
    for (std::uint16_t v : {4, 64, 400, 512, 940, 1019})
    {
        CHECK(util::unpremultiplySample(v, 876, 64) == v);
        CHECK(util::unpremultiplySample(v, 876, 512) == v);
    }
    // α = 0 (key 64): black.
    CHECK(util::unpremultiplySample(700, 0, 64) == 64);
    CHECK(util::unpremultiplySample(300, 0, 512) == 512);
    // α = 1/2 (key 502): straight 940 shaped to 502 comes back.
    CHECK(util::unpremultiplySample(502, 438, 64) == 940);
    CHECK(util::unpremultiplySample(656, 438, 512) == 800); // Cb 800 shaped to 656
    CHECK(util::unpremultiplySample(368, 438, 512) == 224); // below 512 too
    // Clamped to 4..1019.
    CHECK(util::unpremultiplySample(900, 438, 64) == 1019);
    CHECK(util::unpremultiplySample(10, 438, 64) == 4);
    CHECK(util::unpremultiplySample(1000, 1, 512) == 1019);
    CHECK(util::unpremultiplySample(10, 1, 512) == 4);
    // Out-of-range a is taken as opaque.
    CHECK(util::unpremultiplySample(400, 2000, 64) == 400);
}

TEST_CASE("un-premultiply: a v210 row, chroma with the mean α of its two pixels")
{
    // 6 pixels = one v210 group: keys opaque, transparent, half, half,
    // opaque, quarter.
    std::vector<std::uint16_t> const keys = {940, 64, 502, 502, 940, 283};
    std::vector<std::uint16_t> const comps = {
        656, 900, 368, 300, // Cb0 Y0 Cr0 Y1
        656, 502, 368, 283, // Cb1 Y2 Cr1 Y3
        600, 700, 450, 283, // Cb2 Y4 Cr2 Y5
    };
    auto const src = packRow(comps);
    std::vector<std::uint16_t> key(util::keyStride(6));
    std::copy(keys.begin(), keys.end(), key.begin());
    std::vector<std::uint8_t> dst(src.size(), 0);
    util::unpremultiplyV210Row(src.data(), key.data(), 6, dst.data());
    auto const out = unpackRow(dst, 6);

    auto alpha = [&](std::size_t px) {
        return (keys[px] - 64) / 876.0;
    };
    // Luma: its own α.
    CHECK(out[1] == 900); // α = 1
    CHECK(out[3] == 64); // α = 0: black
    CHECK(out[5] == 940); // α = 1/2
    CHECK(out[7] == 502); // 283 at α = 1/2
    CHECK(out[9] == 700);
    CHECK(std::abs(out[11] - reference(283, alpha(5), 64)) <= 1.0);
    // Chroma: the mean α of the pair. Pair 0: (1 + 0) / 2 = 1/2.
    CHECK(out[0] == 800);
    CHECK(out[2] == 224);
    // Pair 1: both 1/2.
    CHECK(out[4] == 800);
    CHECK(out[6] == 224);
    // Pair 2: (1 + 1/4) / 2.
    double const a2 = (alpha(4) + alpha(5)) / 2;
    CHECK(std::abs(out[8] - reference(600, a2, 512)) <= 1.0);
    CHECK(std::abs(out[10] - reference(450, a2, 512)) <= 1.0);

    // In place gives the same.
    auto inPlace = src;
    util::unpremultiplyV210Row(inPlace.data(), key.data(), 6, inPlace.data());
    CHECK(inPlace == dst);
}

TEST_CASE("un-premultiply: fully transparent and fully opaque groups, and random rows against the reference")
{
    std::uint32_t const width = 1920;
    std::mt19937 rng(42);
    std::uniform_int_distribution<int> sample(4, 1019);
    std::uniform_int_distribution<int> keyDist(40, 980); // includes out of range keys

    std::vector<std::uint16_t> comps(width * 2);
    for (auto& c : comps)
    {
        c = static_cast<std::uint16_t>(sample(rng));
    }
    auto const src = packRow(comps);
    std::vector<std::uint16_t> key(util::keyStride(width), util::kKeyTransparent);
    for (std::uint32_t x = 0; x < width; ++x)
    {
        // Groups 0-9 opaque, 10-19 transparent, then random.
        auto const g = x / 6;
        key[x] = g < 10 ? 940 : (g < 20 ? 64 : static_cast<std::uint16_t>(keyDist(rng)));
    }
    std::vector<std::uint8_t> dst(src.size(), 0);
    util::unpremultiplyV210Row(src.data(), key.data(), width, dst.data());
    auto const out = unpackRow(dst, width);

    auto alphaOf = [&](std::uint32_t x) {
        return (std::clamp<int>(key[x], 64, 940) - 64) / 876.0;
    };
    int worst = 0;
    for (std::uint32_t x = 0; x < width; ++x)
    {
        double const ref = reference(comps[2 * x + 1], alphaOf(x), 64);
        worst = std::max(worst, static_cast<int>(std::lround(std::abs(out[2 * x + 1] - ref))));
        // Chroma sample x (Cb for even x, Cr for odd x) of pair x & ~1: the
        // mean α, rounded to the 1/876 grid like the kernel.
        auto const pair = x & ~1U;
        auto const aPair = (std::lround(alphaOf(pair) * 876) + std::lround(alphaOf(pair + 1) * 876) + 1) / 2;
        double const refC = reference(comps[2 * x], aPair / 876.0, 512);
        worst = std::max(worst, static_cast<int>(std::lround(std::abs(out[2 * x] - refC))));
    }
    CHECK(worst <= 1);
    // Opaque groups are copied, transparent groups black.
    for (std::size_t c = 0; c < 60 * 2; ++c)
    {
        CHECK(out[c] == comps[c]);
    }
    for (std::size_t c = 60 * 2; c < 120 * 2; ++c)
    {
        CHECK(out[c] == (c % 2 == 1 ? 64 : 512));
    }
}

TEST_CASE("key samples from the key port's luma, clamped to 64..940, and the v210a alpha plane packing")
{
    // Luma 0, 64, 502, 940, 1023, 300 → keys 64, 64, 502, 940, 940, 300.
    std::vector<std::uint16_t> const comps = {512, 0, 512, 64, 512, 502, 512, 940, 512, 1023, 512, 300};
    auto const row = packRow(comps);
    std::vector<std::uint16_t> key(util::keyStride(6) + 6, 0);
    util::v210LumaToKey(row.data(), 6, key.data());
    CHECK(std::vector<std::uint16_t>(key.begin(), key.begin() + 6) == std::vector<std::uint16_t>{64, 64, 502, 940, 940, 300});

    // Width 4: the padding of the group is transparent.
    std::vector<std::uint16_t> key4(util::keyStride(4), 0);
    util::v210LumaToKey(row.data(), 4, key4.data());
    CHECK(key4[4] == 64);
    CHECK(key4[5] == 64);

    // Three 10-bit samples per 32-bit LE word, sample 3j in bits 0-9.
    std::vector<std::uint16_t> const k = {100, 200, 300, 940};
    std::vector<std::uint8_t> plane(util::alpha10RowBytes(4), 0xff);
    REQUIRE(plane.size() == 8);
    util::packAlpha10(k.data(), 4, plane.data());
    std::uint32_t w0 = 0;
    std::uint32_t w1 = 0;
    std::memcpy(&w0, plane.data(), 4);
    std::memcpy(&w1, plane.data() + 4, 4);
    CHECK(w0 == (100U | (200U << 10) | (300U << 20)));
    CHECK(w1 == 940U);
    std::vector<std::uint16_t> back(4);
    util::unpackAlpha10(plane.data(), 4, back.data());
    CHECK(back == k);

    // A 1080p row: 2560 bytes, round trip.
    std::vector<std::uint16_t> wide(1920);
    for (std::size_t i = 0; i < wide.size(); ++i)
    {
        wide[i] = static_cast<std::uint16_t>(64 + (i * 7) % 877);
    }
    std::vector<std::uint8_t> widePlane(util::alpha10RowBytes(1920));
    CHECK(widePlane.size() == 2560);
    util::packAlpha10(wide.data(), 1920, widePlane.data());
    std::vector<std::uint16_t> wideBack(1920);
    util::unpackAlpha10(widePlane.data(), 1920, wideBack.data());
    CHECK(wideBack == wide);
}

TEST_CASE("a black v210 row")
{
    std::vector<std::uint8_t> row(util::v210RowBytes(1280), 0xee);
    util::blackV210Row(1280, row.data());
    auto const comps = unpackRow(row, 1280);
    for (std::uint32_t x = 0; x < 1280; ++x)
    {
        CHECK(comps[2 * x] == 512);
        CHECK(comps[2 * x + 1] == 64);
    }
}

TEST_CASE("un-premultiply cost per 1080p frame (one core)")
{
    std::uint32_t const width = 1920;
    std::uint32_t const height = 1080;
    std::size_t const rowBytes = util::v210RowBytes(width);
    std::size_t const stride = util::keyStride(width);
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> byte(0, 255);
    std::vector<std::uint8_t> fill(rowBytes * height);
    for (auto& b : fill)
    {
        b = static_cast<std::uint8_t>(byte(rng));
    }
    std::vector<std::uint8_t> out(fill.size());

    auto run = [&](char const* name, auto keyOf) {
        std::vector<std::uint16_t> key(stride * height);
        for (std::uint32_t y = 0; y < height; ++y)
        {
            for (std::uint32_t x = 0; x < stride; ++x)
            {
                key[y * stride + x] = keyOf(x, y);
            }
        }
        constexpr int kFrames = 20;
        auto const start = std::chrono::steady_clock::now();
        for (int f = 0; f < kFrames; ++f)
        {
            for (std::uint32_t y = 0; y < height; ++y)
            {
                util::unpremultiplyV210Row(fill.data() + y * rowBytes, key.data() + y * stride, width, out.data() + y * rowBytes);
            }
        }
        double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / kFrames;
        MESSAGE("un-premultiply 1080p, " << std::string(name) << ": " << ms << " ms per frame");
        // A 1080p50 frame lasts 20 ms; stay well under it.
        CHECK(ms < 15.0);
        return ms;
    };
    {
        // The rest of a fill+key frame: the key port's luma to key samples
        // (key thread) and the key plane packing (composer).
        std::vector<std::uint16_t> key(stride * height);
        std::vector<std::uint8_t> plane(util::alpha10RowBytes(width) * height);
        constexpr int kFrames = 20;
        auto const start = std::chrono::steady_clock::now();
        for (int f = 0; f < kFrames; ++f)
        {
            for (std::uint32_t y = 0; y < height; ++y)
            {
                util::v210LumaToKey(fill.data() + y * rowBytes, width, key.data() + y * stride);
                util::packAlpha10(key.data() + y * stride, width, plane.data() + y * util::alpha10RowBytes(width));
            }
        }
        double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / kFrames;
        MESSAGE("key extraction + key plane packing 1080p: " << ms << " ms per frame");
        CHECK(ms < 15.0);
    }
    std::uniform_int_distribution<int> anyKey(65, 939);
    std::vector<std::uint16_t> randomKeys(stride * height);
    for (auto& k : randomKeys)
    {
        k = static_cast<std::uint16_t>(anyKey(rng));
    }
    // Worst case: every pixel semi-transparent.
    run("every pixel semi-transparent", [&](std::uint32_t x, std::uint32_t y) {
        return randomKeys[y * stride + x];
    });
    // A lower third: the bottom quarter opaque with soft edges, the rest
    // transparent.
    run("lower third", [&](std::uint32_t x, std::uint32_t y) -> std::uint16_t {
        if (y < height * 3 / 4)
        {
            return 64;
        }
        return (x < 8 || x > width - 8 || y < height * 3 / 4 + 4) ? static_cast<std::uint16_t>(502) : static_cast<std::uint16_t>(940);
    });
}

// --- pairing ---------------------------------------------------------------

namespace
{
    constexpr std::uint64_t kPeriod = 20'000'000; // 50 frames/s

    struct Composed
    {
        std::uint64_t grain;
        bool hasKey;
        bool valid;
        std::uint16_t firstKey;
        std::uint8_t firstFillByte;
    };

    struct PairRig
    {
        std::mutex mutex;
        std::vector<Composed> composed;
        std::atomic<int> concurrent{0};
        std::atomic<int> maxConcurrent{0};
        channel::FillKeyPairer pairer{[this](channel::FillKeyPairer::Fill const& f, channel::FillKeyPairer::Key const* k) {
            int const now = ++concurrent;
            int prev = maxConcurrent.load();
            while (now > prev && !maxConcurrent.compare_exchange_weak(prev, now))
            {
            }
            {
                std::lock_guard const lock{mutex};
                composed.push_back({f.grainIndex, k != nullptr, k != nullptr && k->valid, k != nullptr && k->valid ? k->samples[0] : std::uint16_t{0},
                    f.bytes[0]});
            }
            --concurrent;
        }};
        // One 6 × 2 frame of each.
        std::vector<std::uint8_t> fillBytes = std::vector<std::uint8_t>(128 * 2, 0);
        std::vector<std::uint8_t> keyBytes = std::vector<std::uint8_t>(128 * 2, 0);

        PairRig()
        {
            pairer.setFramePeriodNs(kPeriod);
        }

        static channel::FrameStamp stamp(std::uint64_t frame, std::int64_t jitterNs = 0)
        {
            channel::FrameStamp s;
            s.hasHardware = true;
            s.hardwareNs = 1'000'000'000'000ULL + frame * kPeriod + static_cast<std::uint64_t>(jitterNs);
            s.arrivalNs = 5'000'000'000'000ULL + frame * kPeriod;
            return s;
        }

        void fill(std::uint64_t frame, std::int64_t jitterNs = 0)
        {
            fillBytes[0] = static_cast<std::uint8_t>(frame);
            channel::FillKeyPairer::Fill f;
            f.bytes = fillBytes.data();
            f.rowBytes = 128;
            f.width = 6;
            f.height = 2;
            f.stamp = stamp(frame, jitterNs);
            f.grainIndex = 100 + frame;
            pairer.onFill(f);
            fillBytes[0] = 0xee; // the capture's buffer is reused
        }

        void key(std::uint64_t frame, bool signal = true, std::int64_t jitterNs = 0)
        {
            // The key luma of pixel 0 carries the frame number.
            std::uint32_t const word = (512U) | (static_cast<std::uint32_t>(100 + frame % 800) << 10) | (512U << 20);
            std::memcpy(keyBytes.data(), &word, 4);
            pairer.onKey(keyBytes.data(), 128, 6, 2, stamp(frame, jitterNs), signal);
        }

        std::vector<Composed> take()
        {
            std::lock_guard const lock{mutex};
            return composed;
        }
    };
}

TEST_CASE("pairing: key first, the fill composes at once with that key")
{
    PairRig rig;
    rig.key(1, true, 300'000);
    CHECK(rig.take().empty());
    rig.fill(1);
    auto const c = rig.take();
    REQUIRE(c.size() == 1);
    CHECK(c[0].grain == 101);
    CHECK(c[0].hasKey);
    CHECK(c[0].firstKey == 101);
    CHECK(c[0].firstFillByte == 1);
    CHECK(rig.pairer.stats().paired == 1);
}

TEST_CASE("pairing: fill first, the key composes it with a copy of the fill")
{
    PairRig rig;
    rig.fill(1);
    CHECK(rig.take().empty());
    rig.key(1, true, -400'000);
    auto const c = rig.take();
    REQUIRE(c.size() == 1);
    CHECK(c[0].hasKey);
    CHECK(c[0].firstKey == 101);
    CHECK(c[0].firstFillByte == 1); // the copy, not the reused capture buffer
}

TEST_CASE("pairing: a missing key writes the fill without one at the next fill, one frame later")
{
    PairRig rig;
    rig.fill(1);
    rig.fill(2);
    auto c = rig.take();
    REQUIRE(c.size() == 1);
    CHECK(c[0].grain == 101);
    CHECK_FALSE(c[0].hasKey);
    CHECK(c[0].firstFillByte == 1);
    // The key of frame 2 comes: frame 2 pairs.
    rig.key(2);
    c = rig.take();
    REQUIRE(c.size() == 2);
    CHECK(c[1].grain == 102);
    CHECK(c[1].hasKey);
    CHECK(rig.pairer.stats().missing == 1);

    // A fill without signal flushes a waiting fill too.
    rig.fill(3);
    rig.pairer.flushPendingFill();
    c = rig.take();
    REQUIRE(c.size() == 3);
    CHECK(c[2].grain == 103);
    CHECK_FALSE(c[2].hasKey);
}

TEST_CASE("pairing: a newer key writes a waiting fill without key; an old key is dropped")
{
    PairRig rig;
    rig.fill(1);
    rig.key(2); // the key of frame 1 never came
    auto c = rig.take();
    REQUIRE(c.size() == 1);
    CHECK(c[0].grain == 101);
    CHECK_FALSE(c[0].hasKey);
    rig.fill(2);
    c = rig.take();
    REQUIRE(c.size() == 2);
    CHECK(c[1].grain == 102);
    CHECK(c[1].firstKey == 102);

    // A stale key (frame 2 again, after fill 3 waits) does not pair with fill 3.
    rig.fill(3);
    rig.key(2);
    CHECK(rig.take().size() == 2);
    rig.key(3);
    c = rig.take();
    REQUIRE(c.size() == 3);
    CHECK(c[2].firstKey == 103);
}

TEST_CASE("pairing: a key without signal pairs and is marked invalid")
{
    PairRig rig;
    rig.fill(1);
    rig.key(1, false);
    auto const c = rig.take();
    REQUIRE(c.size() == 1);
    CHECK(c[0].hasKey);
    CHECK_FALSE(c[0].valid);
}

TEST_CASE("pairing: hardware timestamps decide; with host timestamps the arrival times")
{
    PairRig rig;
    // Hardware 11 ms apart (more than half of 20 ms): no pair, although the
    // arrival times are equal.
    rig.key(1, true, 11'000'000);
    rig.fill(1);
    CHECK(rig.take().empty());

    PairRig host;
    host.pairer.setMatchOnHardware(false);
    host.key(1, true, 11'000'000);
    host.fill(1);
    auto const c = host.take();
    REQUIRE(c.size() == 1);
    CHECK(c[0].hasKey);
}

TEST_CASE("pairing: two capture threads in either order, every fill written once, in order, never two composes at once")
{
    PairRig rig;
    constexpr std::uint64_t kFrames = 400;
    std::atomic<std::uint64_t> next{0};
    std::atomic<std::uint64_t> fillsDone{0};
    std::atomic<std::uint64_t> keysDone{0};
    std::thread fills([&] {
        std::mt19937 rng(1);
        for (std::uint64_t f = 1; f <= kFrames; ++f)
        {
            while (next.load() < f)
            {
                std::this_thread::yield();
            }
            if (rng() % 2 == 0)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));
            }
            rig.fill(f);
            fillsDone.store(f);
        }
    });
    std::thread keys([&] {
        std::mt19937 rng(2);
        for (std::uint64_t f = 1; f <= kFrames; ++f)
        {
            while (next.load() < f)
            {
                std::this_thread::yield();
            }
            if (rng() % 2 == 0)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));
            }
            rig.key(f);
            keysDone.store(f);
        }
    });
    for (std::uint64_t f = 1; f <= kFrames; ++f)
    {
        // Frame f starts on both threads together; the next frame only
        // once both are through (a capture never runs a frame ahead).
        next.store(f);
        while (fillsDone.load() < f || keysDone.load() < f)
        {
            std::this_thread::yield();
        }
    }
    fills.join();
    keys.join();
    rig.pairer.flushPendingFill();

    auto const c = rig.take();
    REQUIRE(c.size() == kFrames);
    for (std::size_t i = 0; i < c.size(); ++i)
    {
        CHECK(c[i].grain == 101 + i);
        CHECK(c[i].hasKey);
        CHECK(c[i].firstKey == 101 + i);
    }
    CHECK(rig.maxConcurrent.load() == 1);
    CHECK(rig.pairer.stats().dropped == 0);
}

// --- a fill+key channel on the mock card ---------------------------------------

namespace
{
    struct FlowGrain
    {
        std::vector<std::uint8_t> bytes;
        std::uint64_t index = 0;
    };

    /// The newest committed grain of a flow, or the one `back` grains before
    /// it (empty when none).
    FlowGrain newestGrain(mxlbridge::Domain& domain, std::string const& flowId, std::uint64_t back = 0)
    {
        FlowGrain out;
        mxlFlowReader reader = nullptr;
        if (::mxlCreateFlowReader(domain.instance(), flowId.c_str(), nullptr, &reader) != MXL_STATUS_OK)
        {
            return out;
        }
        mxlFlowRuntimeInfo rt{};
        if (::mxlFlowReaderGetRuntimeInfo(reader, &rt) == MXL_STATUS_OK && rt.headIndex > back)
        {
            mxlGrainInfo info{};
            std::uint8_t* payload = nullptr;
            if (::mxlFlowReaderGetGrain(reader, rt.headIndex - back, 100'000'000, &info, &payload) == MXL_STATUS_OK && payload != nullptr)
            {
                out.bytes.assign(payload, payload + info.grainSize);
                out.index = rt.headIndex - back;
            }
        }
        ::mxlReleaseFlowReader(domain.instance(), reader);
        return out;
    }

    struct MockRig
    {
        fs::path path;
        std::unique_ptr<mxlbridge::Domain> domain;
        config::Config global;
        ops::Registry metrics;
        std::unique_ptr<dl::ICard> card;

        explicit MockRig(char const* name, std::map<std::string, std::string> const& mockEnv)
            : path(fs::path(fs::is_directory("/dev/shm") ? "/dev/shm" : fs::temp_directory_path()) /
                   (std::string("mxldl-fillkey-") + name + "-" + std::to_string(::getpid())))
        {
            fs::remove_all(path);
            domain = std::make_unique<mxlbridge::Domain>(path.string());
            auto backend = dl::makeMockBackend(envOf(mockEnv));
            auto opened = backend->openCard({});
            card = std::move(std::get<std::unique_ptr<dl::ICard>>(opened));
        }

        ~MockRig()
        {
            domain.reset();
            fs::remove_all(path);
        }

        /// premultiplied: CHx_KEY_PREMULTIPLIED; straighten: CHx_KEY_STRAIGHTEN.
        config::ChannelConfig channel(bool premultiplied, char const* mode = "HD720p50", bool straighten = false) const
        {
            auto vars = fillKeyEnv();
            vars["CH0_VIDEO_MODE"] = mode;
            vars["CH0_KEY_PREMULTIPLIED"] = premultiplied ? "true" : "false";
            vars["CH0_KEY_STRAIGHTEN"] = straighten ? "true" : "false";
            return config::loadConfig(envOf(vars)).channels[0];
        }

        /// The MXL flow definition JSON of a flow (empty when none).
        std::string flowDef(std::string const& flowId) const
        {
            std::string def(4096, '\0');
            std::size_t size = def.size();
            auto status = ::mxlGetFlowDef(domain->instance(), flowId.c_str(), def.data(), &size);
            if (status == MXL_ERR_INVALID_ARG && size > def.size())
            {
                def.assign(size, '\0');
                status = ::mxlGetFlowDef(domain->instance(), flowId.c_str(), def.data(), &size);
            }
            if (status != MXL_STATUS_OK)
            {
                return {};
            }
            def.resize(std::strlen(def.c_str()));
            return def;
        }
    };

    struct PlaneStats
    {
        std::map<std::uint16_t, std::size_t> alphaValues;
        std::size_t transparentNotBlack = 0; // alpha 64, fill not 64/512/512
        std::size_t opaqueDifferent = 0; // alpha 940, fill luma differs from the bars
        std::size_t notBlack = 0; // any alpha, fill not 64/512/512
    };

    PlaneStats inspect(FlowGrain const& g, std::uint32_t width, std::uint32_t height)
    {
        PlaneStats s;
        std::size_t const fillRow = util::v210RowBytes(width);
        std::size_t const keyRow = util::alpha10RowBytes(width);
        REQUIRE(g.bytes.size() == (fillRow + keyRow) * height);
        std::vector<std::uint16_t> alpha(width);
        for (std::uint32_t y = 0; y < height; ++y)
        {
            util::unpackAlpha10(g.bytes.data() + fillRow * height + keyRow * y, width, alpha.data());
            std::vector<std::uint8_t> row(g.bytes.begin() + static_cast<std::ptrdiff_t>(fillRow * y),
                g.bytes.begin() + static_cast<std::ptrdiff_t>(fillRow * (y + 1)));
            auto const comps = unpackRow(row, width);
            for (std::uint32_t x = 0; x < width; ++x)
            {
                ++s.alphaValues[alpha[x]];
                bool const black = comps[2 * x + 1] == 64 && comps[2 * x] == 512;
                if (!black)
                {
                    ++s.notBlack;
                }
                if (alpha[x] == 64 && !black)
                {
                    ++s.transparentNotBlack;
                }
            }
        }
        return s;
    }
}

TEST_CASE("fill+key channel on the mock card, KEY_STRAIGHTEN: one v210a flow, key in the alpha plane, transparent un-premultiplied to black")
{
    MockRig rig("pair", {{"MOCK_KEY_SUBDEVICES", "1"}});
    auto const ch = rig.channel(true, "HD720p50", true);
    channel::InputChannel in(rig.global, ch, rig.card->subDevice(0), *rig.domain, rig.metrics, "test", &rig.card->subDevice(1));
    in.start();

    auto waitFor = [](auto pred, std::chrono::milliseconds limit) {
        auto const until = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < until)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(20ms);
        }
        return pred();
    };
    REQUIRE(waitFor([&] { return in.status().grainsCommitted.load() >= 20; }, 3000ms));
    CHECK(in.status().keySignalLocked.load());
    auto const missingBefore = in.status().keyMissing.load();

    auto const grain = newestGrain(*rig.domain, ch.videoFlowId.toString());
    REQUIRE_FALSE(grain.bytes.empty());
    auto s = inspect(grain, 1280, 720);
    // The mock key: a 320 × 180 box at 940, rows 540..629 (90 rows) at 502,
    // 64 elsewhere.
    CHECK(s.alphaValues.size() == 3);
    CHECK(s.alphaValues[940] == 320U * 180U);
    CHECK(s.alphaValues[502] == 1280U * 90U);
    CHECK(s.alphaValues[64] == 1280U * 720U - 320U * 180U - 1280U * 90U);
    CHECK(s.transparentNotBlack == 0);
    // Straight: no alpha tag.
    auto const def = rig.flowDef(ch.videoFlowId.toString());
    CHECK(def.find("video/v210a") != std::string::npos);
    CHECK(def.find("urn:x-livemotion:alpha") == std::string::npos);

    // Steady state: every fill finds its key (a few may miss when the mock
    // skips a frame on a loaded machine).
    auto const grainsBefore = in.status().grainsCommitted.load();
    std::this_thread::sleep_for(1000ms);
    CHECK((in.status().keyMissing.load() - missingBefore) * 10 <= in.status().grainsCommitted.load() - grainsBefore);
    in.stop();
}

TEST_CASE("fill+key channel on the mock card, premultiplied (the default): the fill as it comes, the flow tagged premultiplied")
{
    MockRig rig("premul", {{"MOCK_KEY_SUBDEVICES", "1"}});
    auto const ch = rig.channel(true);
    channel::InputChannel in(rig.global, ch, rig.card->subDevice(0), *rig.domain, rig.metrics, "test", &rig.card->subDevice(1));
    in.start();
    auto const until = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < until && in.status().grainsCommitted.load() < 20)
    {
        std::this_thread::sleep_for(20ms);
    }
    REQUIRE(in.status().grainsCommitted.load() >= 20);
    CHECK(in.status().keySignalLocked.load());

    auto const def = rig.flowDef(ch.videoFlowId.toString());
    CHECK(def.find("video/v210a") != std::string::npos);
    CHECK(def.find("\"urn:x-livemotion:alpha\":[\"premultiplied\"]") != std::string::npos);

    auto const grain = newestGrain(*rig.domain, ch.videoFlowId.toString());
    REQUIRE_FALSE(grain.bytes.empty());
    auto s = inspect(grain, 1280, 720);
    CHECK(s.alphaValues[940] == 320U * 180U);
    CHECK(s.alphaValues[502] == 1280U * 90U);
    // No division: the mock's fill (the bars, not shaped) goes through, so
    // transparent pixels keep it.
    CHECK(s.transparentNotBlack > 0);
    std::size_t const fillRow = util::v210RowBytes(1280);
    std::vector<std::uint8_t> const row0(grain.bytes.begin(), grain.bytes.begin() + static_cast<std::ptrdiff_t>(fillRow));
    auto const comps = unpackRow(row0, 1280);
    CHECK(comps[1] != 64); // the bars' first luma, not black
    in.stop();
}

TEST_CASE("fill+key channel on the mock card, premultiplied: key without signal → black fill and a transparent key")
{
    MockRig rig("premul-loss", {{"MOCK_KEY_SUBDEVICES", "1"}, {"MOCK_KEY_LOSS_AFTER_FRAMES", "10"}, {"MOCK_KEY_LOSS_DURATION_FRAMES", "100000"}});
    auto const ch = rig.channel(true);
    channel::InputChannel in(rig.global, ch, rig.card->subDevice(0), *rig.domain, rig.metrics, "test", &rig.card->subDevice(1));
    in.start();
    auto const until = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < until && in.status().keyMissing.load() < 20)
    {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(in.status().keyMissing.load() >= 20);
    auto const grain = newestGrain(*rig.domain, ch.videoFlowId.toString());
    REQUIRE_FALSE(grain.bytes.empty());
    auto s = inspect(grain, 1280, 720);
    CHECK(s.alphaValues.size() == 1);
    CHECK(s.alphaValues[64] == 1280U * 720U);
    // A premultiplied fill over a transparent key would add to what is
    // behind it: it is written black.
    CHECK(s.notBlack == 0);
    in.stop();
}

TEST_CASE("fill+key channel on the mock card: key without signal → transparent key, counted, key unlocked")
{
    MockRig rig("loss", {{"MOCK_KEY_SUBDEVICES", "1"}, {"MOCK_KEY_LOSS_AFTER_FRAMES", "10"}, {"MOCK_KEY_LOSS_DURATION_FRAMES", "100000"}});
    auto const ch = rig.channel(false);
    channel::InputChannel in(rig.global, ch, rig.card->subDevice(0), *rig.domain, rig.metrics, "test", &rig.card->subDevice(1));
    in.start();
    auto const until = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < until && in.status().keyMissing.load() < 20)
    {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(in.status().keyMissing.load() >= 20);
    CHECK_FALSE(in.status().keySignalLocked.load());
    // The fill keeps going.
    CHECK(in.status().signalLocked.load());

    auto const grain = newestGrain(*rig.domain, ch.videoFlowId.toString());
    REQUIRE_FALSE(grain.bytes.empty());
    auto s = inspect(grain, 1280, 720);
    CHECK(s.alphaValues.size() == 1);
    CHECK(s.alphaValues[64] == 1280U * 720U);
    // Not premultiplied, no key: the fill is copied as it is (the bars).
    CHECK(s.transparentNotBlack > 0);
    in.stop();
}

TEST_CASE("fill+key channel on the mock card, interlaced: both planes of each field grain")
{
    MockRig rig("pal", {{"MOCK_KEY_SUBDEVICES", "1"}});
    auto const ch = rig.channel(true, "PAL", true);
    channel::InputChannel in(rig.global, ch, rig.card->subDevice(0), *rig.domain, rig.metrics, "test", &rig.card->subDevice(1));
    in.start();
    auto const until = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < until && in.status().grainsCommitted.load() < 20)
    {
        std::this_thread::sleep_for(20ms);
    }
    REQUIRE(in.status().grainsCommitted.load() >= 20);

    // PAL 720 × 576: a field grain has 288 rows of each plane. The mock key
    // (box over lines 144..287, band over lines 432..503) has half its lines
    // in each field.
    for (std::uint64_t back = 0; back < 2; ++back)
    {
        auto const grain = newestGrain(*rig.domain, ch.videoFlowId.toString(), back);
        REQUIRE_FALSE(grain.bytes.empty());
        auto s = inspect(grain, 720, 288);
        CHECK(s.alphaValues.size() == 3);
        CHECK(s.alphaValues[940] == 180U * 72U);
        CHECK(s.alphaValues[502] == 720U * 36U);
        CHECK(s.alphaValues[64] == 720U * 288U - 180U * 72U - 720U * 36U);
        CHECK(s.transparentNotBlack == 0);
    }
    in.stop();
}

TEST_CASE("VideoWriter::writeFrameWithKey and writeGrain: fill plane, then the key plane at its offset")
{
    MockRig rig("writer", {});
    mxlbridge::VideoFlowParams p;
    p.id = *util::parseUuid("7c1e2d3f-4a5b-4c6d-8e7f-001122334455");
    p.label = "fillkey-writer";
    p.groupHint = "fillkey:Video";
    p.width = 1280;
    p.height = 720;
    p.rateNumerator = 50;
    p.rateDenominator = 1;
    p.withAlpha = true;
    mxlbridge::VideoWriter writer(*rig.domain, p, 1);
    std::size_t const fillPlane = util::v210RowBytes(1280) * 720;
    std::size_t const keyPlane = util::alpha10RowBytes(1280) * 720;
    REQUIRE(writer.grainPayloadSize() == fillPlane + keyPlane);

    std::vector<std::uint8_t> fill(fillPlane, 0x11);
    std::vector<std::uint8_t> key(keyPlane, 0x22);
    REQUIRE(writer.writeFrameWithKey(1000, fill.data(), fill.size(), key.data(), key.size()) == MXL_STATUS_OK);
    auto g = newestGrain(*rig.domain, p.id.toString());
    REQUIRE(g.bytes.size() == fillPlane + keyPlane);
    CHECK(g.bytes[0] == 0x11);
    CHECK(g.bytes[fillPlane - 1] == 0x11);
    CHECK(g.bytes[fillPlane] == 0x22);
    CHECK(g.bytes.back() == 0x22);

    // A short fill still puts the key at the key plane's offset.
    std::vector<std::uint8_t> shortFill(fillPlane / 2, 0x33);
    REQUIRE(writer.writeFrameWithKey(1001, shortFill.data(), shortFill.size(), key.data(), key.size()) == MXL_STATUS_OK);
    g = newestGrain(*rig.domain, p.id.toString());
    CHECK(g.bytes[0] == 0x33);
    CHECK(g.bytes[fillPlane] == 0x22);

    // writeGrain hands out both planes with their row sizes.
    REQUIRE(writer.writeGrain(1002, [&](mxlbridge::VideoWriter::GrainPlanes const& planes) {
        CHECK(planes.rows == 720);
        CHECK(planes.fillRowBytes == util::v210RowBytes(1280));
        CHECK(planes.keyRowBytes == util::alpha10RowBytes(1280));
        CHECK(planes.key == planes.fill + fillPlane);
    }) == MXL_STATUS_OK);
}
