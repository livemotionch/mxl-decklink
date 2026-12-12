// SPDX-License-Identifier: MIT
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdlib>

#include "util/taiclock.hpp"

using namespace mxldl::util;

namespace
{
    constexpr std::uint64_t kS = 1'000'000'000ULL;
    constexpr std::uint64_t kT0 = 1'000'000ULL * kS;

    std::int64_t absDiff(std::uint64_t a, std::uint64_t b)
    {
        return std::llabs(static_cast<std::int64_t>(a - b));
    }
}

TEST_CASE("hardware clock calibration translates timestamps (§3.5)")
{
    HardwareClockCalibrator cal;
    CHECK_FALSE(cal.isCalibrated());
    CHECK(cal.needsRecalibration(0));

    // Hardware clock is TAI shifted by -1000 ns.
    std::uint64_t const tai = kT0;
    std::uint64_t const hw = tai - 1000;
    auto const applied = cal.calibrate(hw, tai);
    REQUIRE(applied.has_value());
    CHECK(*applied == 1000);
    CHECK(cal.isCalibrated());
    CHECK(cal.toTai(hw) == tai);
    CHECK(cal.toTai(hw + 500) == tai + 500);
    CHECK(cal.toTai(hw - 500) == tai - 500); // a frame stamped before the calibration
}

TEST_CASE("an error below the gate is slewed out over the interval, not stepped")
{
    HardwareClockCalibrator cal(10 * kS, 1'000'000ULL);
    cal.calibrate(kT0, kT0); // offset 0
    // 0.5 ms more TAI than hardware after 10 s.
    auto const error = cal.calibrate(kT0 + 10 * kS, kT0 + 10 * kS + 500'000);
    REQUIRE(error.has_value());
    CHECK(*error == 500'000);
    // Continuous at the recalibration: no jump.
    CHECK(absDiff(cal.toTai(kT0 + 10 * kS), kT0 + 10 * kS) < 1000);
    // The rate was measured (50 ppm) and half of the error is out after half the interval.
    CHECK(cal.ratePpm() == doctest::Approx(50.0).epsilon(0.001));
    auto const mid = cal.toTai(kT0 + 15 * kS);
    CHECK(absDiff(mid, kT0 + 15 * kS + 250'000 + 250'000) < 1000); // 5 s at 50 ppm + half the error
}

TEST_CASE("an error above the gate is rejected once with the map kept (§3.5)")
{
    HardwareClockCalibrator cal(10 * kS, 1'000'000ULL);
    cal.calibrate(kT0, kT0);
    auto const before = cal.toTai(kT0 + 10 * kS);
    CHECK_FALSE(cal.calibrate(kT0 + 10 * kS, kT0 + 10 * kS + 5'000'000).has_value());
    CHECK(cal.toTai(kT0 + 10 * kS) == before);
    // A glitch the other way afterwards is rejected too; a normal one is applied.
    CHECK_FALSE(cal.calibrate(kT0 + 20 * kS, kT0 + 20 * kS - 3'000'000).has_value());
    CHECK(cal.calibrate(kT0 + 30 * kS, kT0 + 30 * kS + 100).has_value());
}

TEST_CASE("a confirmed error above the gate is slewed; a clock jump above 50 ms is stepped")
{
    HardwareClockCalibrator cal(10 * kS, 1'000'000ULL, 50'000'000ULL);
    cal.calibrate(kT0, kT0);
    CHECK_FALSE(cal.calibrate(kT0 + 10 * kS, kT0 + 10 * kS + 5'000'000).has_value());
    auto const slewed = cal.calibrate(kT0 + 20 * kS, kT0 + 20 * kS + 5'000'000);
    REQUIRE(slewed.has_value());
    // Continuous at the recalibration, the 5 ms reached one interval later.
    auto const at = cal.toTai(kT0 + 20 * kS);
    CHECK(absDiff(at, kT0 + 20 * kS) < 3'000'000);

    HardwareClockCalibrator jump(10 * kS, 1'000'000ULL, 50'000'000ULL);
    jump.calibrate(kT0, kT0);
    CHECK_FALSE(jump.calibrate(kT0 + 10 * kS, kT0 + 10 * kS + 2 * kS).has_value());
    auto const stepped = jump.calibrate(kT0 + 20 * kS, kT0 + 20 * kS + 2 * kS);
    REQUIRE(stepped.has_value());
    CHECK(jump.toTai(kT0 + 20 * kS) == kT0 + 22 * kS);
}

TEST_CASE("a hardware clock 54 ppm slow against TAI: the map follows it without a jump (lm-ob1-replay1)")
{
    // The DeckLink reference clock runs at the host's raw oscillator rate,
    // CLOCK_TAI is NTP-disciplined 54.3 ppm faster. Frames every 20 ms (hw),
    // recalibration every 10 s with ±20 µs of jitter on the observation.
    constexpr double kPpm = 54.3;
    auto taiOf = [](std::uint64_t hw) {
        return kT0 + static_cast<std::uint64_t>(static_cast<double>(hw - kT0) * (1.0 + kPpm * 1e-6));
    };
    HardwareClockCalibrator cal(10 * kS, 1'000'000ULL);
    cal.calibrate(kT0, kT0);
    std::uint64_t nextCal = kT0 + 10 * kS;
    std::uint64_t previous = cal.toTai(kT0);
    std::int64_t maxStepFromNominal = 0;
    std::int64_t maxErrorAfterSettle = 0;
    int calibrations = 0;
    for (std::uint64_t hw = kT0 + 20'000'000ULL; hw < kT0 + 1800 * kS; hw += 20'000'000ULL)
    {
        if (hw >= nextCal)
        {
            std::int64_t const jitter = (calibrations % 3 - 1) * 20'000; // -20, 0, +20 µs
            auto const r = cal.calibrate(hw, static_cast<std::uint64_t>(static_cast<std::int64_t>(taiOf(hw)) + jitter));
            CHECK(r.has_value()); // nothing rejected: 0.54 ms of drift per 10 s is under the gate
            ++calibrations;
            nextCal += 10 * kS;
        }
        auto const now = cal.toTai(hw);
        // Consecutive frames 20 ms apart: never a jump (here < 50 µs off 20 ms).
        auto const step = static_cast<std::int64_t>(now - previous) - 20'000'000;
        maxStepFromNominal = std::max<std::int64_t>(maxStepFromNominal, std::llabs(step));
        previous = now;
        if (hw > kT0 + 60 * kS)
        {
            maxErrorAfterSettle = std::max(maxErrorAfterSettle, absDiff(now, taiOf(hw)));
        }
    }
    CHECK(maxStepFromNominal < 50'000);
    CHECK(maxErrorAfterSettle < 200'000); // within 0.2 ms of TAI once the rate is known
    CHECK(cal.ratePpm() == doctest::Approx(kPpm).epsilon(0.02));
}

TEST_CASE("rolling recalibration interval (§3.5: 10 s)")
{
    HardwareClockCalibrator cal;
    cal.calibrate(kT0, kT0);
    CHECK_FALSE(cal.needsRecalibration(kT0 + 9 * kS));
    CHECK(cal.needsRecalibration(kT0 + 11 * kS));
}

TEST_CASE("taiNowNs advances monotonically")
{
    auto const a = taiNowNs();
    auto const b = taiNowNs();
    CHECK(b >= a);
    CHECK(a > 1'500'000'000ULL * 1'000'000'000ULL); // after ~2017 in TAI
}
