// SPDX-License-Identifier: MIT
#include "taiclock.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>

#include "logging.hpp"

namespace mxldl::util
{
    namespace
    {
        // The rate is measured across the observations of about this long.
        constexpr std::uint64_t kRateWindowNs = 300'000'000'000ULL;
        // Below this span two observations say nothing reliable about the rate.
        constexpr std::uint64_t kMinRateSpanNs = 5'000'000'000ULL;
        // A measured rate beyond this is not a clock (a jump in between).
        constexpr double kMaxRate = 1e-3;
    }

    std::uint64_t taiNowNs()
    {
        timespec ts{};
        ::clock_gettime(CLOCK_TAI, &ts);
        return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
    }

    HardwareClockCalibrator::HardwareClockCalibrator(std::uint64_t recalibrationIntervalNs, std::uint64_t maxStepNs, std::uint64_t stepNs)
        : _recalibrationIntervalNs(recalibrationIntervalNs)
        , _maxStepNs(maxStepNs)
        , _stepNs(std::max(stepNs, maxStepNs))
    {}

    std::int64_t HardwareClockCalibrator::mapLocked(std::uint64_t hw) const
    {
        auto const d = static_cast<std::int64_t>(hw - _anchorHw); // may be negative (a frame stamped before the anchor)
        auto const fd = static_cast<double>(d);
        double slewed = 0.0;
        if (_slewNs != 0 && d > 0)
        {
            slewed = static_cast<double>(_slewNs) * std::min(1.0, fd / static_cast<double>(_recalibrationIntervalNs));
        }
        return _anchorTai + d + std::llround(fd * _rate + slewed);
    }

    void HardwareClockCalibrator::restartLocked(std::uint64_t hw, std::uint64_t tai)
    {
        _anchorHw = hw;
        _anchorTai = static_cast<std::int64_t>(tai);
        _slewNs = 0;
        _history.clear();
        _history.push_back({hw, tai});
    }

    std::optional<std::int64_t> HardwareClockCalibrator::calibrate(std::uint64_t hardwareNowNs, std::uint64_t taiNow)
    {
        std::lock_guard const lock{_mutex};
        if (!_calibrated)
        {
            _calibrated = true;
            _rate = 0.0;
            _rejectedDeltaNs = 0;
            restartLocked(hardwareNowNs, taiNow);
            _lastCalibrationTai = taiNow;
            return static_cast<std::int64_t>(taiNow) - static_cast<std::int64_t>(hardwareNowNs);
        }

        auto const predicted = mapLocked(hardwareNowNs);
        auto const error = static_cast<std::int64_t>(taiNow) - predicted;
        auto const magnitude = static_cast<std::uint64_t>(error < 0 ? -error : error);
        // A second error above the gate in the same direction is real (a clock
        // that runs at another rate than measured so far, or a jump), not a
        // glitch of one observation.
        bool const confirmed = _rejectedDeltaNs != 0 && (_rejectedDeltaNs < 0) == (error < 0);
        _lastCalibrationTai = taiNow;
        if (magnitude > _maxStepNs && !confirmed)
        {
            log::warn("hw_clock_recalibration_rejected",
                {
                    {"delta_ns", error},
                    {"max_step_ns", _maxStepNs},
                    {"rate_ppm", _rate * 1e6},
                });
            _rejectedDeltaNs = error;
            return std::nullopt;
        }
        _rejectedDeltaNs = 0;

        if (magnitude > _stepNs)
        {
            // A jump of a clock (CLOCK_TAI stepped, the card's clock restarted):
            // slewing it out would take minutes. Start the map again there.
            log::warn("hw_clock_recalibration_stepped",
                {
                    {"delta_ns", error},
                    {"step_ns", _stepNs},
                });
            restartLocked(hardwareNowNs, taiNow);
            return error;
        }

        // The rate across the observations of the last minutes (raw pairs, not
        // the map: its own error does not feed back into the rate).
        _history.push_back({hardwareNowNs, taiNow});
        while (_history.size() > 2 && _history.back().tai - _history[1].tai >= kRateWindowNs)
        {
            _history.pop_front();
        }
        auto const& oldest = _history.front();
        auto const& newest = _history.back();
        if (newest.hw > oldest.hw && newest.hw - oldest.hw >= kMinRateSpanNs)
        {
            auto const dHw = static_cast<double>(newest.hw - oldest.hw);
            auto const dTai = static_cast<double>(static_cast<std::int64_t>(newest.tai - oldest.tai));
            auto const measured = dTai / dHw - 1.0;
            if (std::abs(measured) <= kMaxRate)
            {
                _rate = measured;
            }
        }

        // Continue the map from where it is now (no jump) and slew the error
        // out over the next interval.
        _anchorHw = hardwareNowNs;
        _anchorTai = predicted;
        _slewNs = error;
        if (magnitude > _maxStepNs)
        {
            log::warn("hw_clock_recalibration_slewed",
                {
                    {"delta_ns", error},
                    {"max_step_ns", _maxStepNs},
                    {"rate_ppm", _rate * 1e6},
                    {"slew_ns", _recalibrationIntervalNs},
                });
        }
        return error;
    }

    bool HardwareClockCalibrator::isCalibrated() const
    {
        std::lock_guard const lock{_mutex};
        return _calibrated;
    }

    bool HardwareClockCalibrator::needsRecalibration(std::uint64_t taiNow) const
    {
        std::lock_guard const lock{_mutex};
        if (!_calibrated)
        {
            return true;
        }
        return taiNow - _lastCalibrationTai >= _recalibrationIntervalNs;
    }

    std::uint64_t HardwareClockCalibrator::toTai(std::uint64_t hardwareTimestampNs) const
    {
        std::lock_guard const lock{_mutex};
        return static_cast<std::uint64_t>(mapLocked(hardwareTimestampNs));
    }

    double HardwareClockCalibrator::ratePpm() const
    {
        std::lock_guard const lock{_mutex};
        return _rate * 1e6;
    }
}
