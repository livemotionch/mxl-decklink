// SPDX-License-Identifier: MIT
#include "frameindex.hpp"

#include <mxl/time.h>

#include "interlace.hpp"

namespace mxldl::util
{
    FrameIndexTracker::Result FrameIndexTracker::next(mxlRational const& frameRate, std::uint64_t arrivalTai)
    {
        auto const periodNs = 1'000'000'000ULL * static_cast<std::uint64_t>(frameRate.denominator) / static_cast<std::uint64_t>(frameRate.numerator);
        auto const own = frameStartIndex(frameRate, arrivalTai);
        Result r;
        if (!_valid)
        {
            _valid = true;
            _last = own;
            r.index = own;
            return r;
        }
        auto const predicted = _last + 1;
        auto const start = arrivalTai > periodNs ? arrivalTai - periodNs : 0;
        auto const margin = periodNs / 4;
        // The predicted index's slot (as mxlTimestampToIndex rounds), widened
        // by the margin on both sides.
        bool const steady = ::mxlTimestampToIndex(&frameRate, start + margin) >= predicted &&
                            ::mxlTimestampToIndex(&frameRate, start > margin ? start - margin : 0) <= predicted;
        r.index = steady ? predicted : own;
        r.kind = steady ? Kind::Steady : Kind::Slip;
        r.step = static_cast<std::int64_t>(r.index - _last);
        _last = r.index;
        return r;
    }
}
