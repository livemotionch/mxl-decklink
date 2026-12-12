// SPDX-License-Identifier: MIT
// Input channel: DeckLink capture → MXL flows (SPECIFICATION.md §2.3, §3.6,
// §3.8).
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <utility>
#include <vector>

#include "channel/avdelay.hpp"
#include "channel/fillkey_pairer.hpp"
#include "channel/state.hpp"
#include "config/config.hpp"
#include "decklink/device.hpp"
#include "mxlbridge/ancwriter.hpp"
#include "mxlbridge/audiowriter.hpp"
#include "mxlbridge/domain.hpp"
#include "mxlbridge/videowriter.hpp"
#include "ops/metrics.hpp"
#include "util/frameindex.hpp"
#include "util/taiclock.hpp"

namespace mxldl::channel
{
    class InputChannel
    {
    public:
        /// `keySubDevice`: the sub-device of the key for a fill+key channel
        /// (§3.3), else nullptr.
        InputChannel(config::Config const& globalCfg, config::ChannelConfig const& chCfg, dl::ISubDevice& subDevice, mxlbridge::Domain& domain,
            ops::Registry& metrics, std::string cardIdLabel, dl::ISubDevice* keySubDevice = nullptr,
            std::shared_ptr<AvDelayControl> av = nullptr);
        ~InputChannel();

        InputChannel(InputChannel const&) = delete;
        InputChannel& operator=(InputChannel const&) = delete;

        void start();
        void stop();

        [[nodiscard]] Status const& status() const
        {
            return _status;
        }

        /// GPU_FLOWS (§3.12): the video flow's GPU copy; state "off" when
        /// GPU_FLOWS=off.
        [[nodiscard]] mxlbridge::GpuCopyView gpuCopy() const
        {
            return _gpuStatus->get();
        }

        [[nodiscard]] config::ChannelConfig const& channelConfig() const
        {
            return _cfg;
        }

        /// Housekeeping poll (§2.5): updates signal-lock gauge and performs
        /// the hardware-clock rolling recalibration (§3.5).
        void housekeeping();

        /// Fired after an auto-format change mints replacement MXL flow ids
        /// (§3.8) so an NMOS node can update IS-04/IS-05. Called on the
        /// channel supervisor thread.
        struct RuntimeFlows
        {
            std::string videoId;
            std::vector<std::pair<int, std::string>> audioIds;
            std::optional<std::string> ancId;
            config::VideoMode mode{};
        };
        void setRuntimeFlowsHandler(std::function<void(int channelIndex, RuntimeFlows const&)> handler);

    private:
        struct AudioFlowWriter
        {
            config::AudioFlowConfig cfg;
            util::Uuid flowId;
            std::unique_ptr<mxlbridge::AudioWriter> writer;
        };

        void supervisorLoop();
        bool bringUp();
        void tearDownStreaming();
        void handleFrame(dl::VideoFrameView const& video, dl::AudioPacketView const* audio);
        void handleFormatChange(dl::FormatChange const& fc);
        void performFormatChange();
        std::uint64_t frameTimestampTai(dl::VideoFrameView const& video);
        // Fill+key (§3.3).
        bool openKeyCapture();
        void closeKeyCapture();
        void handleKeyFrame(dl::VideoFrameView const& video);
        /// Writes one fill with its key (nullptr: none came). Runs on the fill
        /// or the key capture thread, which holds _writerMutex shared.
        void composeFillKey(FillKeyPairer::Fill const& fill, FillKeyPairer::Key const* key);

        /// A/V sync (§3.11): applies a new request or capacity (capture
        /// thread, _writerMutex shared). Moves the audio index by exactly the
        /// change, so the resync check does not fire.
        void applyAvDelay();

        void createWriters(config::VideoMode const& mode, util::Uuid const& videoId, std::vector<util::Uuid> const& audioIds,
            std::optional<util::Uuid> const& ancId);
        void destroyWriters();

        config::Config const& _globalCfg;
        config::ChannelConfig _cfg;
        dl::ISubDevice& _subDevice;
        mxlbridge::Domain& _domain;
        std::string _cardIdLabel;

        Status _status;
        std::unique_ptr<dl::ICaptureSession> _capture;

        // Writers guarded by _writerMutex against the format-change path
        // (exclusive); the hot paths (fill and key capture) take it shared
        // with try_lock and never wait — see handleFrame.
        std::shared_mutex _writerMutex;
        std::unique_ptr<mxlbridge::VideoWriter> _videoWriter;
        std::vector<AudioFlowWriter> _audioFlows;
        std::unique_ptr<mxlbridge::AncWriter> _ancWriter;
        std::atomic<bool> _writersValid{false};

        config::VideoMode _currentMode{};
        // The writers' mode, set with them (under _writerMutex exclusive).
        bool _writerInterlaced = false;
        bool _writerBottomFieldFirst = false;

        // Fill+key (§3.3): the key capture, the pairing of its frames with the
        // fill's, and a packed transparent key row (alpha 64).
        dl::ISubDevice* _keySubDevice = nullptr;
        std::unique_ptr<dl::ICaptureSession> _keyCapture;
        std::unique_ptr<FillKeyPairer> _pairer;
        std::vector<std::uint8_t> _transparentKeyRow;
        std::atomic<std::uint64_t> _lastKeyFrameNs{0};
        std::atomic<std::uint32_t> _keyExpectWidth{0}; // the fill's format
        std::atomic<std::uint32_t> _keyExpectHeight{0};
        std::uint64_t _keyRetryAtNs = 0;
        util::HardwareClockCalibrator _hwCalibrator;
        std::atomic<bool> _useHardwareTimestamps{false};
        // The steady frame index (§3.5, capture thread).
        util::FrameIndexTracker _frameIndex;

        // GPU_FLOWS (§3.12): the video flow's GPU copy (owned by the video
        // writer; its status outlives it).
        mxlbridge::GpuSelector _gpuSelector;
        std::shared_ptr<mxlbridge::GpuCopyStatus> _gpuStatus = std::make_shared<mxlbridge::GpuCopyStatus>();
        mxlbridge::GpuCopyMetrics _gpuMetrics;

        // A/V sync (§3.11): the delays in effect (capture thread).
        std::shared_ptr<AvDelayControl> _av;
        std::uint64_t _avGeneration = 0;
        AvApplied _avApplied;
        /// One past the last video grain written (0 = none since the writers
        /// were created): after the video delay shrank, frames whose grains
        /// are not past it are passed over (MXL writes forward only).
        std::uint64_t _videoGrainEnd = 0;
        ops::Gauge* _avVideoGauge = nullptr;
        ops::Gauge* _avAudioGauge = nullptr;

        // Audio index continuity (§3.4).
        std::uint64_t _nextAudioEndIndex = 0;
        bool _audioIndexValid = false;

        // Conversion scratch (8-bit expansion, §3.3).
        std::vector<std::uint8_t> _conversionBuffer;

        // Signal-loss handling (§3.6).
        std::atomic<std::uint64_t> _signalLossSinceTai{0};

        // Format change (§3.8).
        std::mutex _formatChangeMutex;
        std::optional<dl::FormatChange> _pendingFormatChange;
        int _formatChangeCounter = 0;

        std::function<void(int, RuntimeFlows const&)> _runtimeFlows;
        std::thread _supervisor;
        std::atomic<bool> _running{false};
        std::atomic<bool> _streamingUp{false};

        // Metrics (§7.3).
        ops::Counter* _framesTotal = nullptr;
        ops::Counter* _framesDropped = nullptr;
        ops::Counter* _signalLostTotal = nullptr;
        ops::Counter* _formatChangesTotal = nullptr;
        ops::Counter* _reconnectTotal = nullptr;
        ops::Counter* _grainsCommitted = nullptr;
        ops::Counter* _grainsWrittenBytes = nullptr;
        ops::Gauge* _stateGauge = nullptr;
        ops::Gauge* _signalLockGauge = nullptr;
        ops::Gauge* _headIndexGauge = nullptr;
        ops::Gauge* _flowWriterActive = nullptr;
        ops::Counter* _slipsSkipped = nullptr;  // §3.5: an index skipped (the slot filled with the frame)
        ops::Counter* _slipsRepeated = nullptr; // §3.5: an index repeated (the frame dropped)
        ops::Gauge* _hwClockRateGauge = nullptr;
        ops::Gauge* _hwClockCorrectionGauge = nullptr;
        ops::Counter* _keyMissingTotal = nullptr; // fill+key only
        ops::Gauge* _keyLockGauge = nullptr; // fill+key only
        ops::Histogram* _commitLatency = nullptr;
        ops::Histogram* _callbackDuration = nullptr;

        void setState(State s);
    };
}
