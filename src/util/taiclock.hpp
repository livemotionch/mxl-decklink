// SPDX-License-Identifier: MIT
// TAI timestamping per SPECIFICATION.md §3.5.
#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

namespace mxldl::util
{
    /// Nanoseconds since the SMPTE ST 2059-1 / PTP epoch (1970-01-01 TAI),
    /// read from CLOCK_TAI. Matches MXL's own mxlGetTime().
    std::uint64_t taiNowNs();

    /// Timestamp source selection (§3.5): `host` uses CLOCK_TAI at callback
    /// entry, `hardware` calibrates the card's reference clock against
    /// CLOCK_TAI and recalibrates on a rolling basis.
    enum class TimestampSource
    {
        Hardware,
        Host,
    };

    /// Maps a monotonic hardware reference timeline onto CLOCK_TAI (§3.5).
    ///
    /// The map tracks the offset **and the rate** of the hardware clock
    /// against CLOCK_TAI: the DeckLink reference clock runs at the host's raw
    /// oscillator rate while CLOCK_TAI is disciplined by NTP/PTP (54 ppm apart
    /// on lm-ob1-replay1). Each recalibration measures the rate from the paired
    /// observations of the last minutes and removes the remaining offset error
    /// by **slewing** it out over the next interval: the map stays continuous,
    /// it never jumps (before 1.0.8-lm.10 it only corrected the offset, in
    /// steps of 6.5 ms every 2 minutes there, which pushed the frames of every
    /// input over a grain boundary).
    ///
    /// Thread-safe; used from streaming threads (translate) and the
    /// housekeeping thread (recalibrate).
    class HardwareClockCalibrator
    {
    public:
        /// \param recalibrationIntervalNs rolling recalibration period (§3.5: 10 s)
        /// \param maxStepNs an offset error above this is a glitch until the
        ///        next recalibration confirms it in the same direction (§3.5: 1 ms)
        /// \param stepNs a confirmed error above this is stepped at once
        ///        (a clock jump) instead of slewed (§3.5: 50 ms)
        explicit HardwareClockCalibrator(std::uint64_t recalibrationIntervalNs = 10'000'000'000ULL, std::uint64_t maxStepNs = 1'000'000ULL,
            std::uint64_t stepNs = 50'000'000ULL);

        /// Establish (or refine) the map from a paired observation of the
        /// hardware clock and CLOCK_TAI. Returns the offset error being
        /// corrected in ns (the initial offset on the first call), or nullopt
        /// if the error exceeded the gate and only a warning was recorded.
        std::optional<std::int64_t> calibrate(std::uint64_t hardwareNowNs, std::uint64_t taiNowNs);

        /// True if `calibrate` has succeeded at least once.
        [[nodiscard]] bool isCalibrated() const;

        /// True when the rolling recalibration interval has elapsed.
        [[nodiscard]] bool needsRecalibration(std::uint64_t taiNowNs) const;

        /// Translate a hardware timestamp to TAI ns. Requires isCalibrated().
        [[nodiscard]] std::uint64_t toTai(std::uint64_t hardwareTimestampNs) const;

        /// The measured rate of CLOCK_TAI against the hardware clock, in ppm
        /// (positive: TAI runs faster). 0 until two observations are in.
        [[nodiscard]] double ratePpm() const;

    private:
        struct Observation
        {
            std::uint64_t hw;
            std::uint64_t tai;
        };
        [[nodiscard]] std::int64_t mapLocked(std::uint64_t hw) const;
        void restartLocked(std::uint64_t hw, std::uint64_t tai);

        std::uint64_t const _recalibrationIntervalNs;
        std::uint64_t const _maxStepNs;
        std::uint64_t const _stepNs;
        mutable std::mutex _mutex;
        bool _calibrated = false;
        // tai(hw) = anchorTai + d + d * rate + slew * clamp(d / slewNs, 0, 1),
        // d = hw - anchorHw: continuous at the anchor, the slew done after one
        // interval.
        std::uint64_t _anchorHw = 0;
        std::int64_t _anchorTai = 0;
        double _rate = 0.0; // TAI ns per hardware ns, minus 1
        std::int64_t _slewNs = 0;
        std::uint64_t _lastCalibrationTai = 0;
        std::int64_t _rejectedDeltaNs = 0; // last error above the gate, 0 = none
        // Accepted raw observations (the rate is measured across them).
        std::deque<Observation> _history;
    };
}
