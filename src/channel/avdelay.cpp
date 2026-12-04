// SPDX-License-Identifier: MIT
#include "avdelay.hpp"

#include <cmath>
#include <cstdio>

#include <picojson/picojson.h>

namespace mxldl::channel
{
    AvApplied computeAvDelay(AvDelayMs const& ms, mxlRational const& frameRate, bool interlaced)
    {
        AvApplied out;
        if (frameRate.numerator <= 0 || frameRate.denominator <= 0)
        {
            return out;
        }
        auto const num = static_cast<double>(frameRate.numerator);
        auto const den = static_cast<double>(frameRate.denominator);
        double const frameMs = 1000.0 * den / num;
        // ceil, with a tolerance so that an exact multiple (40 ms at 50p)
        // stays that many frames despite floating point.
        double const exactFrames = ms.videoMs / frameMs;
        auto frames = static_cast<std::int64_t>(std::ceil(exactFrames - 1e-9));
        if (frames < 0)
        {
            frames = 0;
        }
        double const excessMs = static_cast<double>(frames) * frameMs - ms.videoMs;
        double const audioMs = ms.audioMs + (excessMs > 0.0 ? excessMs : 0.0);
        out.videoFrames = frames;
        out.videoGrains = interlaced ? 2 * frames : frames;
        out.audioSamples = static_cast<std::int64_t>(std::llround(audioMs * static_cast<double>(kAvAudioRate) / 1000.0));
        out.videoMs = static_cast<double>(frames) * frameMs;
        out.audioMs = static_cast<double>(out.audioSamples) * 1000.0 / static_cast<double>(kAvAudioRate);
        return out;
    }

    std::optional<std::string> avDelayRangeError(char const* name, double ms)
    {
        if (!std::isfinite(ms) || ms < 0.0 || ms > kAvDelayMaxMs)
        {
            return std::string(name) + " must be a number from 0 to 1000 (ms)";
        }
        return std::nullopt;
    }

    AvApplied avAppliedFor(std::int64_t frames, std::int64_t samples, mxlRational const& frameRate, bool interlaced)
    {
        AvApplied out;
        out.videoFrames = frames;
        out.videoGrains = interlaced ? 2 * frames : frames;
        out.audioSamples = samples;
        if (frameRate.numerator > 0 && frameRate.denominator > 0)
        {
            out.videoMs = static_cast<double>(frames) * 1000.0 * static_cast<double>(frameRate.denominator) / static_cast<double>(frameRate.numerator);
        }
        out.audioMs = static_cast<double>(samples) * 1000.0 / static_cast<double>(kAvAudioRate);
        return out;
    }

    std::variant<AvApplied, std::string> fitAvDelay(AvDelayMs const& ms, AvCapacity const& cap)
    {
        if (auto err = avDelayRangeError("video_delay_ms", ms.videoMs))
        {
            return *err;
        }
        if (auto err = avDelayRangeError("audio_delay_ms", ms.audioMs))
        {
            return *err;
        }
        auto const applied = computeAvDelay(ms, cap.frameRate, cap.interlaced);
        if (auto err = avFitError(applied, cap))
        {
            return *err;
        }
        return applied;
    }

    std::optional<std::string> avFitError(AvApplied const& applied, AvCapacity const& cap)
    {
        if (!cap.known)
        {
            return std::nullopt;
        }
        auto const fmtMs = [](std::int64_t n, double perMs) { return avNumber(static_cast<double>(n) / perMs); };
        double const framesPerMs = static_cast<double>(cap.frameRate.numerator) / (1000.0 * static_cast<double>(cap.frameRate.denominator));
        double const samplesPerMs = static_cast<double>(kAvAudioRate) / 1000.0;
        if (!cap.output)
        {
            // Written ahead of real time: MXL keeps grain count - 2 grains
            // (buffer length / 2 samples) readable behind the newest one; half
            // of that stays for the readers, which read behind real time.
            if (cap.videoGrainCount > 0)
            {
                auto const readable = cap.videoGrainCount > 2 ? static_cast<std::int64_t>(cap.videoGrainCount) - 2 : 0;
                auto const maxGrains = readable / 2;
                if (applied.videoGrains > maxGrains)
                {
                    auto const grainsPerFrame = cap.interlaced ? 2 : 1;
                    return "video delay of " + avNumber(applied.videoMs) + " ms (" + std::to_string(applied.videoGrains) +
                           " grains) does not fit the video flow's ring of " + std::to_string(cap.videoGrainCount) + " grains: at most " +
                           fmtMs(maxGrains / grainsPerFrame, framesPerMs) +
                           " ms (half of its readable history stays for the readers); raise the domain's history_duration";
                }
            }
            if (cap.audioBufferLength > 0)
            {
                auto const maxSamples = static_cast<std::int64_t>(cap.audioBufferLength / 4);
                if (applied.audioSamples > maxSamples)
                {
                    return "audio delay of " + avNumber(applied.audioMs) + " ms (" + std::to_string(applied.audioSamples) +
                           " samples, the video's rounding included) does not fit the audio flow's ring of " +
                           std::to_string(cap.audioBufferLength) + " samples: at most " + fmtMs(maxSamples, samplesPerMs) +
                           " ms (half of its readable history stays for the readers); raise the domain's history_duration";
                }
            }
            return std::nullopt;
        }
        // Read behind the newest grain: preroll + read offset + delay inside
        // the readable history (as capReadOffset: grain count - 3 frames,
        // buffer length / 2 samples less one block).
        auto const behind = static_cast<std::int64_t>(cap.prerollFrames) + cap.readOffsetFrames;
        if (cap.videoGrainCount > 0)
        {
            auto const maxFrames = static_cast<std::int64_t>(cap.videoGrainCount) - 3 - behind;
            if (applied.videoFrames > maxFrames)
            {
                return "video delay of " + avNumber(applied.videoMs) + " ms (" + std::to_string(applied.videoFrames) +
                       " frames) does not fit the source flow's history of " + std::to_string(cap.videoGrainCount) + " frames with preroll " +
                       std::to_string(cap.prerollFrames) + " and read offset " + std::to_string(cap.readOffsetFrames) + ": at most " +
                       fmtMs(maxFrames > 0 ? maxFrames : 0, framesPerMs) + " ms; raise the domain's history_duration";
            }
        }
        if (cap.audioBufferLength > 0 && cap.maxSamplesPerFrame > 0)
        {
            auto const spf = static_cast<std::int64_t>(cap.maxSamplesPerFrame);
            auto const maxSamples = static_cast<std::int64_t>(cap.audioBufferLength / 2) - (behind + 1) * spf;
            if (applied.audioSamples > maxSamples)
            {
                return "audio delay of " + avNumber(applied.audioMs) + " ms (" + std::to_string(applied.audioSamples) +
                       " samples, the video's rounding included) does not fit the source flow's history of " +
                       std::to_string(cap.audioBufferLength / 2) + " samples with preroll " + std::to_string(cap.prerollFrames) +
                       " and read offset " + std::to_string(cap.readOffsetFrames) + ": at most " +
                       fmtMs(maxSamples > 0 ? maxSamples : 0, samplesPerMs) + " ms; raise the domain's history_duration";
            }
        }
        return std::nullopt;
    }

    std::variant<AvDelayMs, std::string> parseAvDelayBody(std::string const& body, AvDelayMs const& current)
    {
        picojson::value v;
        auto const err = picojson::parse(v, body);
        if (!err.empty())
        {
            return "invalid JSON: " + err;
        }
        if (!v.is<picojson::object>())
        {
            return std::string("the body must be a JSON object");
        }
        auto const& o = v.get<picojson::object>();
        AvDelayMs out = current;
        bool any = false;
        auto const read = [&o, &any](char const* key, double& dst) -> std::optional<std::string> {
            auto const it = o.find(key);
            if (it == o.end() || it->second.is<picojson::null>())
            {
                return std::nullopt;
            }
            if (!it->second.is<double>())
            {
                return std::string(key) + " must be a number from 0 to 1000 (ms)";
            }
            auto const value = it->second.get<double>();
            if (auto e = avDelayRangeError(key, value))
            {
                return e;
            }
            dst = value;
            any = true;
            return std::nullopt;
        };
        if (auto e = read("video_delay_ms", out.videoMs))
        {
            return *e;
        }
        if (auto e = read("audio_delay_ms", out.audioMs))
        {
            return *e;
        }
        if (!any)
        {
            return std::string("the body needs video_delay_ms and/or audio_delay_ms");
        }
        return out;
    }

    std::string percentDecode(std::string_view s)
    {
        std::string out;
        out.reserve(s.size());
        auto const hex = [](char c) -> int {
            if (c >= '0' && c <= '9')
            {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f')
            {
                return c - 'a' + 10;
            }
            if (c >= 'A' && c <= 'F')
            {
                return c - 'A' + 10;
            }
            return -1;
        };
        for (std::size_t i = 0; i < s.size(); ++i)
        {
            if (s[i] == '%' && i + 2 < s.size())
            {
                auto const hi = hex(s[i + 1]);
                auto const lo = hex(s[i + 2]);
                if (hi >= 0 && lo >= 0)
                {
                    out.push_back(static_cast<char>(hi * 16 + lo));
                    i += 2;
                    continue;
                }
            }
            out.push_back(s[i]);
        }
        return out;
    }

    std::string avNumber(double v)
    {
        if (std::fabs(v - std::round(v)) < 1e-9)
        {
            return std::to_string(static_cast<long long>(std::llround(v)));
        }
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3f", v);
        std::string s = buf;
        while (!s.empty() && s.back() == '0')
        {
            s.pop_back();
        }
        if (!s.empty() && s.back() == '.')
        {
            s.pop_back();
        }
        return s;
    }

    AvDelayControl::AvDelayControl(AvDelayMs start)
        : _requested(start)
    {
    }

    void AvDelayControl::request(AvDelayMs const& ms)
    {
        std::lock_guard const lock{_mutex};
        _requested = ms;
        _generation.fetch_add(1, std::memory_order_acq_rel);
    }

    AvDelayMs AvDelayControl::requested() const
    {
        std::lock_guard const lock{_mutex};
        return _requested;
    }

    std::pair<AvDelayMs, std::uint64_t> AvDelayControl::take() const
    {
        std::lock_guard const lock{_mutex};
        return {_requested, _generation.load(std::memory_order_acquire)};
    }

    void AvDelayControl::markApplied(std::uint64_t gen, AvApplied const& applied)
    {
        std::lock_guard const lock{_mutex};
        _applied = applied;
        _appliedGeneration = gen;
        _error.clear();
    }

    void AvDelayControl::markFailed(std::uint64_t gen, std::string error, AvApplied const& applied)
    {
        std::lock_guard const lock{_mutex};
        _applied = applied;
        _failedGeneration = gen;
        _error = std::move(error);
    }

    void AvDelayControl::setCapacity(AvCapacity const& cap)
    {
        std::lock_guard const lock{_mutex};
        _capacity = cap;
        _generation.fetch_add(1, std::memory_order_acq_rel);
    }

    AvCapacity AvDelayControl::capacity() const
    {
        std::lock_guard const lock{_mutex};
        return _capacity;
    }

    AvDelayControl::View AvDelayControl::view() const
    {
        std::lock_guard const lock{_mutex};
        View v;
        v.requested = _requested;
        v.applied = _applied;
        auto const gen = _generation.load(std::memory_order_acquire);
        if (_failedGeneration == gen)
        {
            v.state = "error";
            v.error = _error;
        }
        else if (_appliedGeneration == gen)
        {
            v.state = "ok";
        }
        else
        {
            v.state = "pending";
        }
        return v;
    }
}
