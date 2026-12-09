// SPDX-License-Identifier: MIT
#include "videowriter.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "util/interlace.hpp"
#include "util/logging.hpp"
#include "util/v210.hpp"

namespace mxldl::mxlbridge
{
    VideoWriter::VideoWriter(Domain& domain, VideoFlowParams const& params, int commitBatchHint)
        : _domain(domain)
        , _width(params.width)
        , _withAlpha(params.withAlpha)
        , _flowIdString(params.id.toString())
    {
        auto const flowDef = buildVideoFlowDef(params);
        auto const options = buildWriterOptions(commitBatchHint);
        bool created = false;
        auto const status = ::mxlCreateFlowWriter(domain.instance(), flowDef.c_str(), options.c_str(), &_writer, &_configInfo, &created);
        if (status != MXL_STATUS_OK)
        {
            throw std::runtime_error("mxlCreateFlowWriter (video " + _flowIdString + ") failed with status " + std::to_string(status));
        }

        // Payload size: totalSlices × sliceSize summed over planes.
        // mxlGrainInfo carries the authoritative value per grain; cache the
        // config-derived value for validation.
        _grainPayloadSize = 0;
        // grainSize is not part of mxlFlowConfigInfo; derive from slice sizes
        // by probing a grain header.
        mxlGrainInfo probe{};
        if (::mxlFlowWriterGetGrainInfo(_writer, 0, &probe) == MXL_STATUS_OK)
        {
            _grainPayloadSize = probe.grainSize;
        }

        log::info("mxl_video_flow_writer_created",
            {
                {"flow_id", _flowIdString},
                {"created", created},
                {"grain_count", _configInfo.discrete.grainCount},
                {"grain_size", static_cast<std::uint64_t>(_grainPayloadSize)},
            });
    }

    VideoWriter::~VideoWriter()
    {
        _gpu.reset();
        if (_writer != nullptr)
        {
            ::mxlReleaseFlowWriter(_domain.instance(), _writer);
        }
    }

    void VideoWriter::enableGpuCopy(GpuSelector const& selector, std::string const& label, std::shared_ptr<GpuCopyStatus> status, GpuCopyMetrics metrics)
    {
        if (!selector.enabled() || _gpu)
        {
            return;
        }
        _gpu = std::make_unique<GpuCopy>(selector, _domain.path(), _flowIdString, _grainPayloadSize, _configInfo.common.grainRate, label, std::move(status),
            metrics);
    }

    mxlStatus VideoWriter::commit(std::uint64_t grainIndex, mxlGrainInfo& info, std::uint8_t const* payload)
    {
        if (!_gpu)
        {
            return ::mxlFlowWriterCommitGrain(_writer, &info);
        }
        bool const complete = (info.flags & MXL_GRAIN_FLAG_INVALID) == 0 && info.validSlices >= info.totalSlices;
        if (complete)
        {
            _gpu->beforeHostCommit(grainIndex, payload, info.grainSize, _arrivalNs.load(std::memory_order_relaxed));
        }
        else
        {
            _gpu->heartbeatOnly();
        }
        auto const status = ::mxlFlowWriterCommitGrain(_writer, &info);
        if (complete)
        {
            _gpu->afterHostCommit(grainIndex);
        }
        return status;
    }

    mxlStatus VideoWriter::writeFrame(std::uint64_t grainIndex, std::uint8_t const* frameData, std::size_t frameBytes)
    {
        mxlGrainInfo info{};
        std::uint8_t* payload = nullptr;
        auto status = ::mxlFlowWriterOpenGrain(_writer, grainIndex, &info, &payload);
        if (status != MXL_STATUS_OK)
        {
            return status;
        }
        auto const n = frameBytes < info.grainSize ? frameBytes : static_cast<std::size_t>(info.grainSize);
        std::memcpy(payload, frameData, n);
        info.flags = 0;
        info.validSlices = info.totalSlices;
        return commit(grainIndex, info, payload);
    }

    mxlStatus VideoWriter::writeField(std::uint64_t grainIndex, std::uint8_t const* frameData, std::size_t frameRowBytes, std::uint32_t frameHeight,
        unsigned parity)
    {
        mxlGrainInfo info{};
        std::uint8_t* payload = nullptr;
        auto status = ::mxlFlowWriterOpenGrain(_writer, grainIndex, &info, &payload);
        if (status != MXL_STATUS_OK)
        {
            return status;
        }
        // The grain's v210 line length (slice 0); the fill rows come first.
        // Never more rows than the grain holds (like writeFrame's cut).
        std::size_t const lineBytes = _configInfo.discrete.sliceSizes[0];
        auto const fieldRows = lineBytes > 0 ? std::min<std::size_t>(frameHeight / 2, info.grainSize / lineBytes) : 0;
        util::extractField(frameData, frameRowBytes, static_cast<std::uint32_t>(fieldRows * 2), parity, payload, lineBytes);
        info.flags = 0;
        info.validSlices = info.totalSlices;
        return commit(grainIndex, info, payload);
    }

    mxlStatus VideoWriter::writeGrain(std::uint64_t grainIndex, std::function<void(GrainPlanes const&)> const& write)
    {
        mxlGrainInfo info{};
        std::uint8_t* payload = nullptr;
        auto status = ::mxlFlowWriterOpenGrain(_writer, grainIndex, &info, &payload);
        if (status != MXL_STATUS_OK)
        {
            return status;
        }
        GrainPlanes planes;
        planes.fill = payload;
        planes.fillRowBytes = _configInfo.discrete.sliceSizes[0];
        if (planes.fillRowBytes == 0)
        {
            planes.fillRowBytes = util::v210RowBytes(_width);
        }
        planes.keyRowBytes = _withAlpha ? util::alpha10RowBytes(_width) : 0;
        std::size_t const rowBytes = planes.fillRowBytes + planes.keyRowBytes;
        planes.rows = static_cast<std::uint32_t>(info.grainSize / rowBytes);
        if (_withAlpha)
        {
            planes.key = payload + planes.fillRowBytes * planes.rows;
        }
        write(planes);
        info.flags = 0;
        info.validSlices = info.totalSlices;
        return commit(grainIndex, info, payload);
    }

    mxlStatus VideoWriter::writeFrameWithKey(std::uint64_t grainIndex, std::uint8_t const* fill, std::size_t fillBytes, std::uint8_t const* key,
        std::size_t keyBytes)
    {
        // v210a layout: fill plane, then the 10-bit key plane. The key goes to
        // the key plane's offset even when `fillBytes` is short of the fill
        // plane (it used to follow the fill bytes).
        return writeGrain(grainIndex, [&](GrainPlanes const& p) {
            std::size_t const fillPlane = p.fillRowBytes * p.rows;
            std::memcpy(p.fill, fill, std::min(fillBytes, fillPlane));
            if (p.key != nullptr)
            {
                std::memcpy(p.key, key, std::min(keyBytes, p.keyRowBytes * p.rows));
            }
        });
    }

    mxlStatus VideoWriter::writePartial(std::uint64_t grainIndex, std::uint8_t const* frameData, std::size_t frameBytes, std::uint16_t validSlices)
    {
        mxlGrainInfo info{};
        std::uint8_t* payload = nullptr;
        auto status = ::mxlFlowWriterOpenGrain(_writer, grainIndex, &info, &payload);
        if (status != MXL_STATUS_OK)
        {
            return status;
        }
        auto const n = frameBytes < info.grainSize ? frameBytes : static_cast<std::size_t>(info.grainSize);
        std::memcpy(payload, frameData, n);
        info.flags = 0;
        info.validSlices = validSlices < info.totalSlices ? validSlices : info.totalSlices;
        return commit(grainIndex, info, payload);
    }

    mxlStatus VideoWriter::writeInvalid(std::uint64_t grainIndex)
    {
        mxlGrainInfo info{};
        std::uint8_t* payload = nullptr;
        auto status = ::mxlFlowWriterOpenGrain(_writer, grainIndex, &info, &payload);
        if (status != MXL_STATUS_OK)
        {
            return status;
        }
        info.flags = MXL_GRAIN_FLAG_INVALID;
        return commit(grainIndex, info, payload);
    }
}
