// SPDX-License-Identifier: MIT
// Video grain writing (SPECIFICATION.md §2.3).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/rational.h>

#include "mxlbridge/domain.hpp"
#include "mxlbridge/flowdef.hpp"
#include "mxlbridge/gpucopy.hpp"

namespace mxldl::mxlbridge
{
    class VideoWriter
    {
    public:
        /// Creates (or opens) the flow and its writer. Throws on failure.
        VideoWriter(Domain& domain, VideoFlowParams const& params, int commitBatchHint);
        ~VideoWriter();

        VideoWriter(VideoWriter const&) = delete;
        VideoWriter& operator=(VideoWriter const&) = delete;

        /// Copies one full v210 frame into the grain at `grainIndex` and
        /// commits it. `frameBytes` must equal grainSize (single-plane v210)
        /// or the fill-plane size for v210a. Returns MXL status.
        mxlStatus writeFrame(std::uint64_t grainIndex, std::uint8_t const* frameData, std::size_t frameBytes);

        /// Interlaced flow: copies the frame lines of `parity` (parity,
        /// parity + 2, ...) of a woven v210 frame into the field grain at
        /// `grainIndex` (height / 2 rows) and commits it. For v210a only the
        /// fill rows are written.
        mxlStatus writeField(std::uint64_t grainIndex, std::uint8_t const* frameData, std::size_t frameRowBytes, std::uint32_t frameHeight,
            unsigned parity);

        /// The planes of an open grain: `rows` fill rows (v210) and, for
        /// video/v210a, `rows` key rows after them (3 × 10-bit per 32-bit
        /// word, util::alpha10RowBytes). A field grain has height / 2 rows.
        struct GrainPlanes
        {
            std::uint8_t* fill = nullptr;
            std::size_t fillRowBytes = 0;
            std::uint8_t* key = nullptr; // nullptr for video/v210
            std::size_t keyRowBytes = 0;
            std::uint32_t rows = 0;
        };

        /// Opens the grain at `grainIndex`, lets `write` fill its planes in
        /// place and commits it.
        mxlStatus writeGrain(std::uint64_t grainIndex, std::function<void(GrainPlanes const&)> const& write);

        /// Writes fill+key planes for video/v210a flows: `fillBytes` (the
        /// whole fill plane) then `keyBytes` (the whole key plane).
        mxlStatus writeFrameWithKey(std::uint64_t grainIndex, std::uint8_t const* fill, std::size_t fillBytes, std::uint8_t const* key,
            std::size_t keyBytes);

        /// Commits an invalid grain (§3.5: signal-loss gap marking).
        mxlStatus writeInvalid(std::uint64_t grainIndex);

        /// Commits `frameData` with only `validSlices` of the grain's slices
        /// valid (a writer that commits slice by slice; tests).
        mxlStatus writePartial(std::uint64_t grainIndex, std::uint8_t const* frameData, std::size_t frameBytes, std::uint16_t validSlices);

        /// GPU_FLOWS (§3.12): this flow becomes the native writer of its
        /// mxl-gpu copy on that GPU. Every complete grain is uploaded and
        /// published in the copy before its host commit (while the copy has
        /// readers). Call once, right after construction.
        void enableGpuCopy(GpuSelector const& selector, std::string const& label, std::shared_ptr<GpuCopyStatus> status, GpuCopyMetrics metrics);

        /// TAI time the frame being written arrived from the card (GPU copy
        /// statistics only; 0 = unknown).
        void setFrameArrival(std::uint64_t taiNs)
        {
            _arrivalNs.store(taiNs, std::memory_order_relaxed);
        }

        [[nodiscard]] mxlRational grainRate() const
        {
            return _configInfo.common.grainRate;
        }

        [[nodiscard]] std::uint32_t actualGrainCount() const
        {
            return _configInfo.discrete.grainCount;
        }

        [[nodiscard]] std::size_t grainPayloadSize() const
        {
            return _grainPayloadSize;
        }

        [[nodiscard]] std::string const& flowId() const
        {
            return _flowIdString;
        }

    private:
        /// Commits `info` (payload `payload`): a complete, valid grain goes
        /// into the GPU copy first (in step), anything else beats its heart.
        mxlStatus commit(std::uint64_t grainIndex, mxlGrainInfo& info, std::uint8_t const* payload);

        Domain& _domain;
        std::uint32_t _width = 0;
        bool _withAlpha = false;
        mxlFlowWriter _writer = nullptr;
        mxlFlowConfigInfo _configInfo{};
        std::size_t _grainPayloadSize = 0;
        std::string _flowIdString;
        // Destroyed before the flow writer (it page-locked the host grains).
        std::unique_ptr<GpuCopy> _gpu;
        std::atomic<std::uint64_t> _arrivalNs{0};
    };
}
