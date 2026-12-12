// SPDX-License-Identifier: MIT
// A steady frame index for an input (SPECIFICATION.md §3.5).
#pragma once

#include <cstdint>

#include <mxl/rational.h>

namespace mxldl::util
{
    /// The TAI frame index of each captured frame, kept steady: a frame takes
    /// the index after the previous frame's as long as its start lies in that
    /// index's slot widened by a quarter frame on each side. Only a frame
    /// outside it — the input really slipped a frame against the TAI clock
    /// (a source not locked to it: once an hour at 6 ppm), a signal or clock
    /// jump — takes the index of its own start (util::frameStartIndex).
    ///
    /// Without it a source whose frames start near a slot edge flipped
    /// between two indexes with the jitter of its timestamps (or a correction
    /// of the clock map): a skipped index (a grain never written, read as
    /// invalid) and a repeated one (a frame dropped) each time.
    class FrameIndexTracker
    {
    public:
        enum class Kind
        {
            Start,  // the first frame (or after reset): the index of its start
            Steady, // the index after the previous frame's
            Slip,   // the index of its own start, not the next one
        };
        struct Result
        {
            std::uint64_t index = 0;
            Kind kind = Kind::Start;
            /// index - previous index (1 when steady; 0: the frame repeats the
            /// previous index, 2: one index skipped). 0 for Start.
            std::int64_t step = 0;
        };

        /// The index of the frame that arrived at `arrivalTai` (one frame
        /// period after its start).
        Result next(mxlRational const& frameRate, std::uint64_t arrivalTai);

        /// Forget the previous frame (signal loss, format change, restart).
        void reset() { _valid = false; }

    private:
        bool _valid = false;
        std::uint64_t _last = 0;
    };
}
