// SPDX-License-Identifier: MIT
// A/V sync delays per channel (SPECIFICATION.md §3.11; the stack's A/V sync
// contract v1): video and audio delay in ms, applied live.
//
// Inputs stamp a path that much later than the arrival-based stamp; outputs
// read a path that much later. Video moves in whole frames: the video delay
// is rounded up to whole frames and the excess is added to the audio delay,
// so the difference between both stays exact to the sample.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <mxl/rational.h>

namespace mxldl::channel
{
    /// Largest delay per path (ms).
    constexpr double kAvDelayMaxMs = 1000.0;
    /// Audio sample rate of every flow of this function.
    constexpr std::int64_t kAvAudioRate = 48000;

    /// The delays as requested (ms, 0..kAvDelayMaxMs).
    struct AvDelayMs
    {
        double videoMs = 0.0;
        double audioMs = 0.0;
        bool operator==(AvDelayMs const&) const = default;
    };

    /// The delays as applied, after rounding.
    struct AvApplied
    {
        std::int64_t videoFrames = 0; // whole frames
        std::int64_t videoGrains = 0; // grains: frames, × 2 for interlaced (one field per grain)
        std::int64_t audioSamples = 0; // 48 kHz samples, the excess of the video included
        double videoMs = 0.0; // videoFrames × frame duration
        double audioMs = 0.0; // audioSamples / 48
        bool operator==(AvApplied const&) const = default;
    };

    /// Rounds a request for a video mode (frame rate; interlaced: two field
    /// grains per frame): frames = ceil(video / frame), audio = audio +
    /// frames × frame − video, in samples rounded to the nearest.
    AvApplied computeAvDelay(AvDelayMs const& ms, mxlRational const& frameRate, bool interlaced);

    /// The applied delays of `frames` video frames and `samples` audio
    /// samples in a video mode.
    AvApplied avAppliedFor(std::int64_t frames, std::int64_t samples, mxlRational const& frameRate, bool interlaced);

    /// Why applied delays do not fit a channel's rings, or nothing.
    struct AvCapacity;
    std::optional<std::string> avFitError(AvApplied const& applied, AvCapacity const& cap);

    /// Nothing when the value is a valid delay, else why not.
    std::optional<std::string> avDelayRangeError(char const* name, double ms);

    /// What a channel's rings can hold, set by the channel when its flows are
    /// open. Inputs write ahead of real time: half of the readable history
    /// stays for the readers. Outputs read behind the newest grain: preroll +
    /// read offset + delay must stay inside the readable history.
    struct AvCapacity
    {
        bool known = false; // flows open (else only the range is checked)
        bool output = false;
        mxlRational frameRate{50, 1};
        bool interlaced = false;
        /// Inputs: the video flow's grain count (field grains when
        /// interlaced). Outputs: frames readable (VideoReader::grainCount).
        /// 0 = no video flow.
        std::uint32_t videoGrainCount = 0;
        /// Shortest audio ring (samples); 0 = no audio flow.
        std::uint32_t audioBufferLength = 0;
        // Outputs only.
        int prerollFrames = 0;
        int readOffsetFrames = 0;
        std::size_t maxSamplesPerFrame = 0;
    };

    /// The delays a request becomes for this capacity, or why they do not fit
    /// (a 422 for the API).
    std::variant<AvApplied, std::string> fitAvDelay(AvDelayMs const& ms, AvCapacity const& cap);

    /// Parses the body of `PUT /api/v1/av/{id}`: `video_delay_ms` and/or
    /// `audio_delay_ms` (numbers, 0..1000); a key left out keeps `current`.
    std::variant<AvDelayMs, std::string> parseAvDelayBody(std::string const& body, AvDelayMs const& current);

    /// Percent-decodes a URL path segment ("SDI%20in%202" → "SDI in 2").
    std::string percentDecode(std::string_view s);

    /// A number for JSON: integral values without decimals, else up to 3.
    std::string avNumber(double v);

    /// The delay state of one channel, shared by the channel (which applies
    /// it) and the web API (which sets and reports it). Outlives channel
    /// restarts, so a restarted channel starts with the last request.
    class AvDelayControl
    {
    public:
        explicit AvDelayControl(AvDelayMs start = {});

        /// A new request; the channel applies it on its next frame.
        void request(AvDelayMs const& ms);
        [[nodiscard]] AvDelayMs requested() const;
        /// Bumped by each request (and by each new capacity).
        [[nodiscard]] std::uint64_t generation() const
        {
            return _generation.load(std::memory_order_acquire);
        }
        /// The request and its generation, read together.
        [[nodiscard]] std::pair<AvDelayMs, std::uint64_t> take() const;

        /// The channel applied generation `gen`.
        void markApplied(std::uint64_t gen, AvApplied const& applied);
        /// Generation `gen` could not be applied (`applied` = what is in
        /// effect instead).
        void markFailed(std::uint64_t gen, std::string error, AvApplied const& applied);

        void setCapacity(AvCapacity const& cap);
        [[nodiscard]] AvCapacity capacity() const;

        struct View
        {
            AvDelayMs requested;
            AvApplied applied;
            std::string state; // "ok" | "pending" | "error"
            std::optional<std::string> error;
        };
        [[nodiscard]] View view() const;

    private:
        mutable std::mutex _mutex;
        AvDelayMs _requested;
        std::atomic<std::uint64_t> _generation{1};
        std::uint64_t _appliedGeneration = 0;
        std::uint64_t _failedGeneration = 0;
        AvApplied _applied;
        std::string _error;
        AvCapacity _capacity;
    };
}
