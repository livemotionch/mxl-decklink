// SPDX-License-Identifier: MIT
#include <doctest/doctest.h>

#include <initializer_list>

#include <mxl/time.h>

#include "util/frameindex.hpp"
#include "util/interlace.hpp"

using namespace mxldl::util;

namespace
{
    constexpr mxlRational k50p{50, 1};
    constexpr std::uint64_t kPeriod = 20'000'000ULL;
    // A frame k that started `phase` ns after its TAI slot's start arrives one
    // period later.
    std::uint64_t arrival(std::uint64_t k, std::int64_t phase)
    {
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(::mxlIndexToTimestamp(&k50p, k) + kPeriod) + phase);
    }
}

TEST_CASE("the first frame takes the index of its start; the next ones follow")
{
    FrameIndexTracker t;
    auto const k = 89'852'956'000ULL;
    auto r = t.next(k50p, arrival(k, 2'000'000));
    CHECK(r.kind == FrameIndexTracker::Kind::Start);
    CHECK(r.index == frameStartIndex(k50p, arrival(k, 2'000'000)));
    for (std::uint64_t i = 1; i < 100; ++i)
    {
        r = t.next(k50p, arrival(r.index + 1, 2'000'000));
        CHECK(r.kind == FrameIndexTracker::Kind::Steady);
        CHECK(r.step == 1);
    }
}

TEST_CASE("frames whose start jitters across a slot edge keep consecutive indexes")
{
    // The phase of lm-ob1-replay1's sources: right at a slot edge, the
    // timestamps moving ±4 ms (jitter, a clock correction). Before, each
    // crossing skipped or repeated an index.
    FrameIndexTracker t;
    auto const k0 = 1'000'000ULL;
    auto const edge = static_cast<std::int64_t>(::mxlIndexToTimestamp(&k50p, k0 + 1) - ::mxlIndexToTimestamp(&k50p, k0)); // one slot
    auto r = t.next(k50p, arrival(k0, edge / 2)); // start in the middle of the rounding edge
    auto const first = r.index;
    std::int64_t const swings[] = {-4'000'000, 4'000'000, -3'000'000, 3'500'000, 0, -4'900'000, 4'900'000};
    std::uint64_t i = 1;
    for (int round = 0; round < 50; ++round)
    {
        for (auto const s : swings)
        {
            r = t.next(k50p, arrival(k0 + i, edge / 2 + s));
            CHECK(r.kind == FrameIndexTracker::Kind::Steady);
            CHECK(r.index == first + i);
            ++i;
        }
    }
}

TEST_CASE("a source faster than TAI repeats one index once per slip; a slower one skips one")
{
    // 6 ppm: 20 ms in about 55 minutes. Simulated faster: 1 µs per frame.
    for (int direction : {-1, 1})
    {
        FrameIndexTracker t;
        auto const k0 = 5'000'000ULL;
        // Start in the middle of the slot (mxlTimestampToIndex rounds: the slot
        // of k is t_k ± 10 ms): the first slip after 15 ms, then every 20 ms.
        auto r = t.next(k50p, arrival(k0, 0));
        int slips = 0;
        std::int64_t slipStep = 0;
        // The source's frames: period 20 ms ± 1 µs against TAI.
        std::uint64_t arrive = arrival(k0, 0);
        for (int f = 1; f < 60'000; ++f)
        {
            arrive += kPeriod + static_cast<std::uint64_t>(direction * -1'000); // direction +1: faster source (shorter period)
            r = t.next(k50p, arrive);
            if (r.kind == FrameIndexTracker::Kind::Slip)
            {
                ++slips;
                slipStep = r.step;
            }
            else
            {
                CHECK(r.step == 1);
            }
        }
        // 60 000 frames × 1 µs = 60 ms: slips at 15, 35 and 55 ms, each by one.
        CHECK(slips == 3);
        CHECK(slipStep == (direction > 0 ? 0 : 2));
    }
}

TEST_CASE("a jump of the timestamps takes the index of the frame's start at once; reset starts again")
{
    FrameIndexTracker t;
    auto const k0 = 7'000'000ULL;
    auto r = t.next(k50p, arrival(k0, 5'000'000));
    r = t.next(k50p, arrival(k0 + 1, 5'000'000));
    CHECK(r.step == 1);
    r = t.next(k50p, arrival(k0 + 500, 5'000'000));
    CHECK(r.kind == FrameIndexTracker::Kind::Slip);
    CHECK(r.index == frameStartIndex(k50p, arrival(k0 + 500, 5'000'000)));
    t.reset();
    r = t.next(k50p, arrival(k0 + 100, 5'000'000));
    CHECK(r.kind == FrameIndexTracker::Kind::Start);
}
