// SPDX-License-Identifier: MIT
// Fill+key input (SPECIFICATION.md §3.3): pairs the frames of the fill
// capture with those of the key capture. The two captures call back on
// different threads and in either order. Whoever arrives second composes;
// a fill whose key does not come is composed without one (a transparent key)
// when the next fill arrives, so after at most one frame period, and never
// later than that. The steady state adds no latency.
//
// Locking: one mutex guards the slot states and the job queue and is only
// held for bookkeeping, never while copying or composing. Exactly one thread
// composes at a time (the "composer"); a thread that finds work while the
// other one composes queues it and returns, it never waits.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace mxldl::channel
{
    /// When a frame was captured: its arrival (host clock) and, when the card
    /// reports it, its hardware reference timestamp (same clock on all
    /// sub-devices of a card).
    struct FrameStamp
    {
        std::uint64_t arrivalNs = 0;
        bool hasHardware = false;
        std::uint64_t hardwareNs = 0;
    };

    class FillKeyPairer
    {
    public:
        /// A fill frame. As argument of onFill the bytes are the capture's
        /// (valid during the call); in a compose call they may be a copy.
        struct Fill
        {
            std::uint8_t const* bytes = nullptr;
            std::size_t rowBytes = 0;
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            FrameStamp stamp;
            std::uint64_t grainIndex = 0; // the fill channel's grain (interlaced: the first field's)
            std::uint64_t tai = 0;
        };

        /// A key frame as the pairer keeps it: the key port's luma, one
        /// sample per pixel (util::keyStride(width) per row).
        struct Key
        {
            std::vector<std::uint16_t> samples;
            std::size_t stride = 0;
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            FrameStamp stamp;
            bool valid = false; // false: the key port had no signal
        };

        /// Writes one fill with its key. `key` is nullptr when the key did not
        /// come in time; it may be a key without signal (valid false). Only
        /// one compose runs at a time.
        using Compose = std::function<void(Fill const& fill, Key const* key)>;

        explicit FillKeyPairer(Compose compose);

        FillKeyPairer(FillKeyPairer const&) = delete;
        FillKeyPairer& operator=(FillKeyPairer const&) = delete;

        /// Frames pair when their stamps are within half of this period.
        void setFramePeriodNs(std::uint64_t periodNs);
        /// Compare hardware timestamps when both frames have one (otherwise,
        /// and when false, the arrival times).
        void setMatchOnHardware(bool on);

        /// Fill capture thread: a fill frame with signal.
        void onFill(Fill const& fill);
        /// Fill capture thread: a fill frame without signal. A fill still
        /// waiting for its key is written without it.
        void flushPendingFill();
        /// Key capture thread: one key frame (v210). `hasSignal` false: the
        /// key port has no signal or another format.
        void onKey(std::uint8_t const* v210, std::size_t rowBytes, std::uint32_t width, std::uint32_t height, FrameStamp const& stamp,
            bool hasSignal);

        /// Forgets every waiting frame. Only while neither capture calls in
        /// (stopped, or both kept out by the caller).
        void reset();

        struct Stats
        {
            std::uint64_t paired = 0; // composed with a key frame
            std::uint64_t missing = 0; // composed without a key frame
            std::uint64_t dropped = 0; // no free slot (should not happen)
        };
        [[nodiscard]] Stats stats() const;

    private:
        static constexpr std::size_t kSlots = 3;
        static constexpr int kNone = -1;

        enum class SlotState
        {
            Free,
            Writing, // owned by the thread that fills it
            Pending, // waits for its partner
            Queued, // in a job
        };

        struct FillSlot
        {
            std::vector<std::uint8_t> bytes;
            Fill meta;
            SlotState state = SlotState::Free;
        };

        struct KeySlot
        {
            Key key;
            SlotState state = SlotState::Free;
            std::uint64_t seq = 0; // age, for reusing the oldest pending key
        };

        struct Job
        {
            int fill = kNone; // fill slot; kNone: the direct fill
            int key = kNone; // key slot; kNone: no key
        };

        // All under _mutex.
        [[nodiscard]] std::int64_t diffNs(FrameStamp const& a, FrameStamp const& b) const; // a − b
        [[nodiscard]] bool matches(FrameStamp const& a, FrameStamp const& b) const;
        int pendingKeyFor(FrameStamp const& fill);
        int takeFreeFill();
        void pushJob(Job job);
        bool claimComposer();

        void execute(Job const& job, Fill const* direct);
        void releaseLocked(Job const& job);
        /// Runs queued jobs until the queue is empty, then gives up the
        /// composer role unless `release` is false. Call only as the composer.
        void drain(bool release = true);
        /// Copies `fill` into a slot and queues it (with `key`) or leaves it
        /// pending for its key.
        void stash(Fill const& fill, int key);

        Compose _compose;
        mutable std::mutex _mutex;
        std::array<FillSlot, kSlots> _fills;
        std::array<KeySlot, kSlots + 1> _keys;
        std::array<Job, 2 * kSlots + 2> _queue;
        std::size_t _queueHead = 0;
        std::size_t _queueSize = 0;
        bool _composing = false;
        std::uint64_t _keySeq = 0;
        std::int64_t _halfPeriodNs = 10'000'000;
        bool _matchOnHardware = true;

        std::atomic<std::uint64_t> _paired{0};
        std::atomic<std::uint64_t> _missing{0};
        std::atomic<std::uint64_t> _dropped{0};
    };
}
