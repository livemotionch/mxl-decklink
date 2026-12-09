// SPDX-License-Identifier: MIT
// GPU copies of an input's video flow (GPU_FLOWS, Livemotion; SPECIFICATION.md §3.12).
//
// With GPU_FLOWS set, an input's video flow is the "native" writer of its
// mxl-gpu copy (livemotionch/mxl-gpu 0.3, docs/protocol.md §4): each grain is
// uploaded from the host grain into the copy's slot and published there
// BEFORE the host grain is committed ("in step"), so a GPU reader (mixer,
// multiviewer, replay) can wait for the copy exactly as it would for the
// host grain, and no mxl-gpu-agent sits in the path. The copy is the host
// grain's bytes as they are (v210, v210a fill + key).
//
// libmxl-gpu.so is loaded at run time (it loads libcuda and libmxl itself):
// an image or host without it, or without a GPU, runs exactly as before.
// The setup (CUDA allocation, taking the copy over from an agent) runs on a
// thread of its own; the capture thread only uploads, and only while the copy
// has readers. Any GPU error disables the copy of that flow (logged once);
// the host path is never held up by the GPU or changed by it.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <mxl/rational.h>

#include "ops/metrics.hpp"

namespace mxldl::mxlbridge
{
    /// GPU_FLOWS: off | auto (the first GPU) | a CUDA ordinal | a GPU UUID.
    struct GpuSelector
    {
        enum class Kind
        {
            Off,
            Auto,
            Ordinal,
            Uuid,
        };
        Kind kind = Kind::Off;
        int ordinal = 0;
        std::array<std::uint8_t, 16> uuid{};

        [[nodiscard]] bool enabled() const
        {
            return kind != Kind::Off;
        }

        bool operator==(GpuSelector const&) const = default;
    };

    /// Parses GPU_FLOWS: `off`, `auto`, an ordinal (0..63) or a GPU UUID
    /// (`GPU-xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx` as nvidia-smi -L prints it,
    /// with or without `GPU-` and dashes). nullopt when invalid.
    std::optional<GpuSelector> parseGpuSelector(std::string const& text);

    /// The UUID as nvidia-smi prints it (GPU-xxxxxxxx-xxxx-…).
    std::string gpuUuidString(std::array<std::uint8_t, 16> const& uuid);

    /// What /statusz and /api/status show for an input's GPU copy.
    struct GpuCopyView
    {
        /// off: GPU_FLOWS=off. starting: the copy is being set up. waiting:
        /// another filler (an agent) has not let go yet. idle: the copy is
        /// ours, no reader (nothing is uploaded). active: uploading every
        /// grain. unavailable: no libmxl-gpu, no CUDA, no such GPU (the
        /// input runs without a copy). error: a GPU call failed; the copy of
        /// this flow is off until the flow is opened again.
        std::string state = "off";
        std::string reason;
        int gpu = -1;
        std::string gpuUuid;
        std::uint32_t slots = 0;
        std::uint64_t generation = 0;
        bool readers = false;
        std::uint64_t uploads = 0; // grains published in the copy
        std::uint64_t skipped = 0; // grains committed without upload (no reader)
        std::uint64_t errors = 0;
        double uploadsPerSecond = 0;
        double uploadMs = 0; // begin → GPU commit per grain, smoothed
        double uploadMsMax = 0; // largest in the last second
        double publishAfterEndMs = 0; // GPU grain published, after the grain's end time (smoothed; negative with an A/V delay)
        double publishAfterArrivalMs = 0; // GPU grain published, after the frame arrived from the card (smoothed)
        double hostAfterGpuUs = 0; // host commit after the GPU commit (smoothed)
    };

    /// One JSON object (/statusz, /api/status): state, reason, gpu,
    /// gpu_uuid, slots, generation, readers, uploads, uploads_per_s,
    /// upload_ms, upload_ms_max, publish_after_end_ms,
    /// publish_after_arrival_ms, host_after_gpu_us,
    /// skipped, errors.
    std::string gpuCopyJson(GpuCopyView const& v);

    /// Written by the copy, read by the channel (outlives a flow's copy).
    class GpuCopyStatus
    {
    public:
        [[nodiscard]] GpuCopyView get() const
        {
            std::lock_guard const lock{_mutex};
            return _view;
        }

        template<typename F>
        void update(F&& f)
        {
            std::lock_guard const lock{_mutex};
            f(_view);
        }

    private:
        mutable std::mutex _mutex;
        GpuCopyView _view;
    };

    /// Instruments of one input (may be null).
    struct GpuCopyMetrics
    {
        ops::Gauge* uploading = nullptr; // 1 while every grain is uploaded
        ops::Counter* uploads = nullptr;
        ops::Counter* errors = nullptr;
        ops::Histogram* uploadSeconds = nullptr;
    };

    class GpuCopy
    {
    public:
        GpuCopy(GpuSelector selector, std::string domainPath, std::string flowId, std::uint64_t grainSize, mxlRational grainRate, std::string label,
            std::shared_ptr<GpuCopyStatus> status, GpuCopyMetrics metrics);
        ~GpuCopy();

        GpuCopy(GpuCopy const&) = delete;
        GpuCopy& operator=(GpuCopy const&) = delete;

        /// Grain `index` is complete in RAM (`payload`, `size` bytes, the
        /// host grain): while the copy has readers, uploads it into its slot
        /// and publishes it there. Call right before the host commit. Never
        /// throws; never waits for the setup.
        /// `arrivalNs`: TAI time the frame arrived from the card (0: unknown).
        void beforeHostCommit(std::uint64_t index, std::uint8_t const* payload, std::uint64_t size, std::uint64_t arrivalNs = 0);

        /// Right after the host commit of `index` (timing only).
        void afterHostCommit(std::uint64_t index);

        /// A grain committed without a copy (invalid, partial): the copy's
        /// heartbeat only (readers find no grain and read the host one).
        void heartbeatOnly();

        /// libmxl-gpu.so.0 with every function this needs; `why` when not.
        static bool libraryAvailable(std::string* why = nullptr);

    private:
        struct Impl;
        std::unique_ptr<Impl> _impl;
    };
}
