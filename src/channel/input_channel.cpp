// SPDX-License-Identifier: MIT
#include "input_channel.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#include <mxl/time.h>

#include "util/audioconv.hpp"
#include "util/fillkey.hpp"
#include "util/interlace.hpp"
#include "util/logging.hpp"
#include "util/threading.hpp"
#include "util/v210.hpp"

namespace mxldl::channel
{
    namespace
    {
        // §3.7: 500 ms → 1 s → 2 s → 5 s → 10 s, then constant 10 s.
        constexpr std::uint64_t kBackoffMs[] = {500, 1000, 2000, 5000, 10000};

        std::uint64_t backoffForAttempt(std::size_t attempt)
        {
            constexpr std::size_t n = sizeof(kBackoffMs) / sizeof(kBackoffMs[0]);
            return kBackoffMs[attempt < n ? attempt : n - 1];
        }

        // §3.8: grace period so readers can consume the last valid grain.
        constexpr auto kFormatChangeGrace = std::chrono::seconds(5);

        // Fill+key: a key capture that failed to open is tried again after this.
        constexpr std::uint64_t kKeyRetryNs = 5'000'000'000ULL;
        // Fill+key: no key frame for this long counts as no key signal.
        constexpr std::uint64_t kKeyStaleNs = 500'000'000ULL;

        std::uint64_t framePeriodNs(config::VideoMode const& mode)
        {
            return static_cast<std::uint64_t>(1'000'000'000ULL * static_cast<std::uint64_t>(mode.rateDenominator) /
                                              static_cast<std::uint64_t>(mode.rateNumerator));
        }

        config::VideoMode autoStartMode()
        {
            // Auto-detect channels start with a common HD mode; the card
            // reports the real signal via VideoInputFormatChanged.
            return *config::lookupVideoMode("HD1080p50");
        }
    }

    InputChannel::InputChannel(config::Config const& globalCfg, config::ChannelConfig const& chCfg, dl::ISubDevice& subDevice,
        mxlbridge::Domain& domain, ops::Registry& metrics, std::string cardIdLabel, dl::ISubDevice* keySubDevice,
        std::shared_ptr<AvDelayControl> av)
        : _globalCfg(globalCfg)
        , _cfg(chCfg)
        , _subDevice(subDevice)
        , _domain(domain)
        , _cardIdLabel(std::move(cardIdLabel))
        , _keySubDevice(keySubDevice)
        , _av(av ? std::move(av) : std::make_shared<AvDelayControl>(AvDelayMs{chCfg.avVideoDelayMs, chCfg.avAudioDelayMs}))
    {
        _useHardwareTimestamps.store(globalCfg.timestampSource == config::TimestampSourceCfg::Hardware);
        _status.setActiveVideoFlowId(_cfg.videoFlowId.toString());

        ops::Labels const labels = {
            {"card_id", _cardIdLabel},
            {"channel_index", std::to_string(_cfg.index)},
            {"channel_label", _cfg.label},
            {"direction", "input"},
            {"subdevice_index", std::to_string(_cfg.subdeviceIndex)},
        };
        _framesTotal = &metrics.counter("mxl_decklink_frames_total", "Frames processed", labels);
        _framesDropped = &metrics.counter("mxl_decklink_frames_dropped_total", "Frames dropped", labels);
        _signalLostTotal = &metrics.counter("mxl_decklink_signal_lost_total", "Signal loss events", labels);
        _formatChangesTotal = &metrics.counter("mxl_decklink_format_changes_total", "Input format changes", labels);
        _reconnectTotal = &metrics.counter("mxl_decklink_reconnect_total", "Channel reconnect attempts", labels);
        _grainsCommitted = &metrics.counter("mxl_decklink_grains_committed_total", "MXL grains committed", labels);
        _grainsWrittenBytes = &metrics.counter("mxl_decklink_grains_written_bytes_total", "Bytes written into MXL grains", labels);
        {
            auto skipLabels = labels;
            skipLabels.emplace_back("kind", "skipped");
            auto repeatLabels = labels;
            repeatLabels.emplace_back("kind", "repeated");
            char const* const help = "Frames that slipped against the TAI grid (§3.5): an index skipped (its slot filled with the frame) or repeated (the frame dropped)";
            _slipsSkipped = &metrics.counter("mxl_decklink_frame_slips_total", help, skipLabels);
            _slipsRepeated = &metrics.counter("mxl_decklink_frame_slips_total", help, repeatLabels);
        }
        _hwClockRateGauge = &metrics.gauge("mxl_decklink_hw_clock_rate_ppm", "Measured rate of CLOCK_TAI against the card's hardware clock in ppm (§3.5)", labels);
        _hwClockCorrectionGauge =
            &metrics.gauge("mxl_decklink_hw_clock_correction_ns", "Offset error slewed out at the last hardware clock recalibration in ns (§3.5)", labels);
        _stateGauge = &metrics.gauge("mxl_decklink_channel_state", "Channel state (0=init 1=healthy 2=degraded 3=failed)", labels);
        _signalLockGauge = &metrics.gauge("mxl_decklink_signal_lock", "Input signal lock (0/1)", labels);
        _headIndexGauge = &metrics.gauge("mxl_decklink_ringbuffer_head_index", "Last committed grain index", labels);
        _flowWriterActive = &metrics.gauge("mxl_decklink_flow_writer_active", "Flow writer active (0/1)", labels);
        _commitLatency = &metrics.histogram("mxl_decklink_grain_commit_latency_seconds", "Grain open→commit latency", ops::Registry::latencyBuckets(),
            labels);
        _callbackDuration =
            &metrics.histogram("mxl_decklink_callback_duration_seconds", "DeckLink callback duration", ops::Registry::latencyBuckets(), labels);
        {
            // A/V sync (§3.11): the applied delay, after rounding.
            auto avLabels = labels;
            avLabels.emplace_back("channel", _cfg.label);
            auto videoLabels = avLabels;
            videoLabels.emplace_back("essence", "video");
            avLabels.emplace_back("essence", "audio");
            char const* const help = "A/V sync: applied delay of the path in ms (inputs: stamped later; video in whole frames, its excess added to audio)";
            _avVideoGauge = &metrics.gauge("mxl_decklink_av_delay_ms", help, videoLabels);
            _avAudioGauge = &metrics.gauge("mxl_decklink_av_delay_ms", help, avLabels);
            _avVideoGauge->set(0);
            _avAudioGauge->set(0);
        }

        if (auto const sel = mxlbridge::parseGpuSelector(globalCfg.gpuFlows); sel && sel->enabled())
        {
            // GPU_FLOWS (§3.12): the video flow's GPU copy.
            _gpuSelector = *sel;
            _gpuMetrics.uploading = &metrics.gauge("mxl_decklink_gpu_copy_uploading", "GPU_FLOWS: grains uploaded into the GPU copy (1: it has readers)", labels);
            _gpuMetrics.uploads = &metrics.counter("mxl_decklink_gpu_copy_uploads_total", "GPU_FLOWS: grains published in the GPU copy before their host commit", labels);
            _gpuMetrics.errors = &metrics.counter("mxl_decklink_gpu_copy_errors_total", "GPU_FLOWS: GPU errors (the copy of that flow goes off)", labels);
            _gpuMetrics.uploadSeconds = &metrics.histogram("mxl_decklink_gpu_copy_upload_seconds", "GPU_FLOWS: begin → GPU commit of a grain (upload)",
                ops::Registry::latencyBuckets(), labels);
        }

        if (_cfg.isFillKey())
        {
            _keyMissingTotal = &metrics.counter("mxl_decklink_key_missing_total", "Fill+key: fills written with a transparent key (no key in time)", labels);
            _keyLockGauge = &metrics.gauge("mxl_decklink_key_signal_lock", "Fill+key: key input signal lock (0/1)", labels);
            _pairer = std::make_unique<FillKeyPairer>([this](FillKeyPairer::Fill const& fill, FillKeyPairer::Key const* key) {
                composeFillKey(fill, key);
            });
        }
    }

    InputChannel::~InputChannel()
    {
        stop();
    }

    void InputChannel::setState(State s)
    {
        auto const prev = _status.state.exchange(s);
        _stateGauge->set(static_cast<double>(static_cast<int>(s)));
        if (prev != s)
        {
            log::info("channel_state_changed",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"direction", "input"},
                    {"from", stateName(prev)},
                    {"to", stateName(s)},
                });
        }
    }

    void InputChannel::start()
    {
        _running.store(true);
        _supervisor = std::thread([this] {
            util::setThreadName("in-ch" + std::to_string(_cfg.index));
            if (_globalCfg.rtSched)
            {
                if (auto const err = util::setRealtimePriority(_globalCfg.realtimePriority))
                {
                    log::warn("rt_priority_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                }
            }
            if (_globalCfg.cpuPinList)
            {
                if (auto const err = util::pinToCpus(*_globalCfg.cpuPinList))
                {
                    log::warn("cpu_pin_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                }
            }
            supervisorLoop();
        });
    }

    void InputChannel::stop()
    {
        _running.store(false);
        if (_supervisor.joinable())
        {
            _supervisor.join();
        }
        tearDownStreaming();
    }

    void InputChannel::supervisorLoop()
    {
        std::size_t attempt = 0;
        while (_running.load())
        {
            if (!_streamingUp.load())
            {
                if (attempt > 0)
                {
                    _reconnectTotal->inc();
                    _status.reconnects.fetch_add(1);
                }
                if (bringUp())
                {
                    attempt = 0;
                }
                else
                {
                    setState(State::Failed);
                    auto const waitMs = backoffForAttempt(attempt++);
                    log::warn("channel_bringup_failed",
                        {
                            {"channel_index", _cfg.index},
                            {"channel_label", _cfg.label},
                            {"retry_in_ms", waitMs},
                        });
                    for (std::uint64_t waited = 0; waited < waitMs && _running.load(); waited += 50)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    continue;
                }
            }

            // Pending auto-detect format change (§3.8) — executed here so the
            // SDK callback stays non-blocking.
            bool havePending = false;
            {
                std::lock_guard const lock{_formatChangeMutex};
                havePending = _pendingFormatChange.has_value();
            }
            if (havePending)
            {
                performFormatChange();
            }

            // Fill+key: open the key capture again when it failed.
            if (_cfg.isFillKey() && _keySubDevice != nullptr && !_keyCapture && util::taiNowNs() >= _keyRetryAtNs)
            {
                if (!openKeyCapture())
                {
                    _keyRetryAtNs = util::taiNowNs() + kKeyRetryNs;
                }
            }

            // §3.6: reset cycle after prolonged signal loss.
            auto const lossSince = _signalLossSinceTai.load();
            if (lossSince != 0)
            {
                auto const now = util::taiNowNs();
                if (now - lossSince > static_cast<std::uint64_t>(_globalCfg.signalLossTimeoutS) * 1'000'000'000ULL)
                {
                    log::warn("signal_loss_stream_reset",
                        {
                            {"channel_index", _cfg.index},
                            {"channel_label", _cfg.label},
                            {"timeout_s", _globalCfg.signalLossTimeoutS},
                        });
                    _capture->resetStreams();
                    _signalLossSinceTai.store(util::taiNowNs());
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    bool InputChannel::bringUp()
    {
        setState(State::Init);
        try
        {
            _currentMode = _cfg.isAutoMode() ? autoStartMode() : *_cfg.videoMode;
            _status.setActiveModeName(_currentMode.name);

            // §3.10 step 5: verify the mode (explicit modes only; §3.2).
            if (!_cfg.isAutoMode() && !_subDevice.supportsMode(_currentMode, config::Direction::Input))
            {
                log::error("video_mode_not_supported",
                    {
                        {"channel_index", _cfg.index},
                        {"video_mode", _currentMode.name},
                    });
                return false;
            }

            // §3.10 step 6: MXL writers before DeckLink enable.
            std::vector<util::Uuid> audioIds;
            audioIds.reserve(_cfg.audioFlows.size());
            for (auto const& af : _cfg.audioFlows)
            {
                audioIds.push_back(af.flowId);
            }
            createWriters(_currentMode, _cfg.videoFlowId, audioIds, _cfg.ancFlowId);

            // §3.10 steps 7–9.
            _capture = _subDevice.openCapture();
            if (!_capture)
            {
                log::error("open_capture_failed", {{"channel_index", _cfg.index}});
                destroyWriters();
                return false;
            }

            dl::ICaptureSession::Params params;
            params.mode = _currentMode;
            params.enableFormatDetection = _cfg.isAutoMode();
            params.pixelFormat = _cfg.pixelFormat;
            params.audioEnable = _cfg.audioEnable;
            params.audioChannelCount = _cfg.audioChannelCount;
            params.audioSampleType = _cfg.audioSampleType;
            params.collectAncPackets = _cfg.ancEnable;

            dl::CaptureCallbacks callbacks;
            callbacks.onFrame = [this](dl::VideoFrameView const& v, dl::AudioPacketView const* a) {
                handleFrame(v, a);
            };
            callbacks.onFormatChanged = [this](dl::FormatChange const& fc) {
                handleFormatChange(fc);
            };

            if (auto const err = _capture->enable(params, std::move(callbacks)))
            {
                log::error("capture_enable_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                _capture.reset();
                destroyWriters();
                return false;
            }

            // §3.5: initial hardware-clock calibration.
            if (_useHardwareTimestamps.load())
            {
                if (auto const hwNow = _capture->hardwareClockNowNs())
                {
                    _hwCalibrator.calibrate(*hwNow, util::taiNowNs());
                }
                else
                {
                    log::warn("hardware_timestamp_unavailable",
                        {
                            {"channel_index", _cfg.index},
                            {"details", "falling back to host CLOCK_TAI timestamps"},
                        });
                    _useHardwareTimestamps.store(false);
                }
            }

            // Fill+key: the key capture runs before the fill's, so the first
            // fills find their keys.
            if (_cfg.isFillKey())
            {
                _pairer->setMatchOnHardware(_useHardwareTimestamps.load());
                if (_keySubDevice == nullptr)
                {
                    log::error("key_subdevice_missing",
                        {
                            {"channel_index", _cfg.index},
                            {"key_subdevice_index", *_cfg.keySubdeviceIndex},
                            {"details", "the card has no such sub-device; the fill is written with a transparent key"},
                        });
                }
                else if (!openKeyCapture())
                {
                    // The fill stays on (with a transparent key); the supervisor retries.
                    _keyRetryAtNs = util::taiNowNs() + kKeyRetryNs;
                }
            }

            if (auto const err = _capture->start())
            {
                log::error("capture_start_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                closeKeyCapture();
                _capture->disable();
                _capture.reset();
                destroyWriters();
                return false;
            }

            _audioIndexValid = false;
            _frameIndex.reset();
            _streamingUp.store(true);
            setState(State::Healthy);
            log::info("input_channel_started",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"video_mode", _currentMode.name},
                    {"flow_id", _status.activeVideoFlowId()},
                });
            return true;
        }
        catch (std::exception const& e)
        {
            log::error("input_channel_bringup_exception", {{"channel_index", _cfg.index}, {"details", e.what()}});
            closeKeyCapture();
            _capture.reset();
            destroyWriters();
            return false;
        }
    }

    bool InputChannel::openKeyCapture()
    {
        auto capture = _keySubDevice->openCapture();
        if (!capture)
        {
            log::warn("key_capture_open_failed", {{"channel_index", _cfg.index}, {"key_subdevice_index", *_cfg.keySubdeviceIndex}});
            return false;
        }
        // Video only, in the fill's mode (auto mode: the fill's detected
        // mode). A key in another format arrives without signal: no key.
        dl::ICaptureSession::Params params;
        params.mode = _currentMode;
        params.enableFormatDetection = false;
        params.pixelFormat = config::PixelFormat::YUV10;
        params.audioEnable = false;
        params.collectAncPackets = false;
        dl::CaptureCallbacks callbacks;
        callbacks.onFrame = [this](dl::VideoFrameView const& v, dl::AudioPacketView const* /*audio*/) {
            handleKeyFrame(v);
        };
        if (auto const err = capture->enable(params, std::move(callbacks)))
        {
            log::warn("key_capture_enable_failed", {{"channel_index", _cfg.index}, {"details", *err}});
            return false;
        }
        if (auto const err = capture->start())
        {
            log::warn("key_capture_start_failed", {{"channel_index", _cfg.index}, {"details", *err}});
            capture->disable();
            return false;
        }
        _keyCapture = std::move(capture);
        log::info("key_capture_started",
            {
                {"channel_index", _cfg.index},
                {"key_subdevice_index", *_cfg.keySubdeviceIndex},
                {"video_mode", _currentMode.name},
                {"premultiplied", _cfg.keyPremultiplied},
                {"flow_alpha", _cfg.isPremultipliedFlow() ? "premultiplied" : "straight"},
            });
        return true;
    }

    void InputChannel::closeKeyCapture()
    {
        if (_keyCapture)
        {
            _keyCapture->stop();
            _keyCapture->disable();
            _keyCapture.reset();
        }
        _status.keySignalLocked.store(false);
    }

    void InputChannel::tearDownStreaming()
    {
        _streamingUp.store(false);
        closeKeyCapture();
        if (_capture)
        {
            _capture->stop();
            _capture->disable();
            _capture.reset();
        }
        destroyWriters();
    }

    void InputChannel::createWriters(config::VideoMode const& mode, util::Uuid const& videoId, std::vector<util::Uuid> const& audioIds,
        std::optional<util::Uuid> const& ancId)
    {
        std::lock_guard const lock{_writerMutex};
        _videoGrainEnd = 0;
        _writerInterlaced = mode.interlaced;
        _keyExpectWidth.store(mode.width);
        _keyExpectHeight.store(mode.height);
        _writerBottomFieldFirst = mode.bottomFieldFirst;
        if (_pairer)
        {
            _pairer->reset();
            _pairer->setFramePeriodNs(framePeriodNs(mode));
            _transparentKeyRow.assign(util::alpha10RowBytes(mode.width), 0);
            std::vector<std::uint16_t> const transparent(mode.width, util::kKeyTransparent);
            util::packAlpha10(transparent.data(), mode.width, _transparentKeyRow.data());
        }

        if (_cfg.videoMxlActive && !videoId.isNil())
        {
            mxlbridge::VideoFlowParams vp;
            vp.id = videoId;
            vp.label = _cfg.videoFlowLabel.empty() ? _cardIdLabel + "-ch" + std::to_string(_cfg.index) + "-video" : _cfg.videoFlowLabel;
            vp.description = "mxl-decklink input channel " + std::to_string(_cfg.index) + " video";
            vp.groupHint = _cfg.groupHint + ":Video";
            vp.sourceId = _cfg.sourceId;
            vp.deviceId = _cfg.deviceId;
            vp.width = mode.width;
            vp.height = mode.height;
            vp.rateNumerator = mode.rateNumerator;
            vp.rateDenominator = mode.rateDenominator;
            vp.interlaced = mode.interlaced;
            vp.bottomFieldFirst = mode.bottomFieldFirst;
            vp.withAlpha = _cfg.isFillKey();
            vp.premultipliedAlpha = _cfg.isPremultipliedFlow();
            _videoWriter = std::make_unique<mxlbridge::VideoWriter>(_domain, vp, _cfg.commitBatchHintVideo);
            if (_gpuSelector.enabled())
            {
                _videoWriter->enableGpuCopy(_gpuSelector, _cfg.label, _gpuStatus, _gpuMetrics);
            }

            // §4.2 deviation note (IMPLEMENTATION_PLAN.md §3): the actual ring
            // depth is governed by the domain history duration.
            if (static_cast<int>(_videoWriter->actualGrainCount()) != _cfg.effectiveGrainCount())
            {
                log::warn("grain_count_differs",
                    {
                        {"channel_index", _cfg.index},
                        {"requested", _cfg.effectiveGrainCount()},
                        {"actual", _videoWriter->actualGrainCount()},
                        {"details", "ring depth is set by the domain history duration (options.json)"},
                    });
            }
        }

        _audioFlows.clear();
        if (_cfg.audioEnable)
        {
            _audioFlows.reserve(_cfg.audioFlows.size());
            for (std::size_t i = 0; i < _cfg.audioFlows.size(); ++i)
            {
                auto const& afCfg = _cfg.audioFlows[i];
                util::Uuid const id = (i < audioIds.size()) ? audioIds[i] : afCfg.flowId;
                if (id.isNil() || !afCfg.mxlActive)
                {
                    continue; // nil rejected at config time; mxlActive is the IS-05 master_enable
                }
                mxlbridge::AudioFlowParams ap;
                ap.id = id;
                ap.label = afCfg.label.empty() ? _cardIdLabel + "-ch" + std::to_string(_cfg.index) + "-audio" + std::to_string(afCfg.index + 1)
                                               : afCfg.label;
                ap.description = "mxl-decklink input channel " + std::to_string(_cfg.index) + " audio flow " + std::to_string(afCfg.index);
                ap.groupHint = _cfg.groupHint + ":Audio";
                ap.sourceId = _cfg.sourceId;
                ap.deviceId = _cfg.deviceId;
                ap.channelCount = static_cast<std::uint32_t>(afCfg.channelCount);
                AudioFlowWriter slot;
                slot.cfg = afCfg;
                slot.flowId = id;
                slot.writer = std::make_unique<mxlbridge::AudioWriter>(_domain, ap, _cfg.commitBatchHintAudio);
                _audioFlows.push_back(std::move(slot));
            }
        }

        if (_cfg.ancEnable && _cfg.ancMxlActive && ancId && !ancId->isNil())
        {
            mxlbridge::AncFlowParams np;
            np.id = *ancId;
            np.label = _cardIdLabel + "-ch" + std::to_string(_cfg.index) + "-anc";
            np.description = "mxl-decklink input channel " + std::to_string(_cfg.index) + " ancillary data";
            np.groupHint = _cfg.groupHint + ":ANC";
            np.sourceId = _cfg.sourceId;
            np.deviceId = _cfg.deviceId;
            // Interlaced: one ANC grain per field, at the field rate (shared
            // convention, util/interlace.hpp).
            np.rateNumerator = mode.interlaced ? 2 * mode.rateNumerator : mode.rateNumerator;
            np.rateDenominator = mode.rateDenominator;
            _ancWriter = std::make_unique<mxlbridge::AncWriter>(_domain, np);
        }

        // A/V sync (§3.11): what the new rings can hold ahead of real time.
        // A new capacity bumps the generation: the capture thread applies the
        // request again for this mode.
        {
            AvCapacity cap;
            cap.known = true;
            cap.output = false;
            cap.frameRate = mxlRational{mode.rateNumerator, mode.rateDenominator};
            cap.interlaced = mode.interlaced;
            cap.videoGrainCount = _videoWriter ? static_cast<std::uint32_t>(_videoWriter->actualGrainCount()) : 0;
            for (auto const& afw : _audioFlows)
            {
                if (afw.writer)
                {
                    auto const length = afw.writer->bufferLength();
                    cap.audioBufferLength = cap.audioBufferLength == 0 ? length : std::min(cap.audioBufferLength, length);
                }
            }
            _av->setCapacity(cap);
        }

        bool const anyWriter = static_cast<bool>(_videoWriter) || !_audioFlows.empty() || static_cast<bool>(_ancWriter);
        _writersValid.store(anyWriter);
        _flowWriterActive->set(anyWriter ? 1 : 0);
    }

    void InputChannel::destroyWriters()
    {
        _writersValid.store(false);
        std::lock_guard const lock{_writerMutex};
        if (_pairer)
        {
            // No capture thread is inside the pairer: both need the lock.
            _pairer->reset();
        }
        _videoWriter.reset();
        _audioFlows.clear();
        _ancWriter.reset();
        _flowWriterActive->set(0);
    }

    void InputChannel::applyAvDelay()
    {
        auto const [requested, gen] = _av->take();
        auto const cap = _av->capacity();
        auto const previous = _avApplied;
        auto const fitted = fitAvDelay(requested, cap);
        AvApplied next;
        if (auto const* applied = std::get_if<AvApplied>(&fitted))
        {
            next = *applied;
        }
        else
        {
            // Keep the delays in effect (frames and samples) when they still
            // fit these rings, else none (a new format with a shorter ring).
            auto const kept = avAppliedFor(previous.videoFrames, previous.audioSamples, cap.frameRate, cap.interlaced);
            next = avFitError(kept, cap) ? AvApplied{} : kept;
            log::warn("av_delay_rejected",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"video_delay_ms", requested.videoMs},
                    {"audio_delay_ms", requested.audioMs},
                    {"details", std::get<std::string>(fitted)},
                });
        }
        if (_audioIndexValid && next.audioSamples != previous.audioSamples)
        {
            // The next packet continues at the index moved by the change: a
            // gap (silence) when the delay grows; when it shrinks, the
            // writer refuses samples before its last one until the index
            // passes it (a skip).
            auto const delta = next.audioSamples - previous.audioSamples;
            _nextAudioEndIndex = static_cast<std::uint64_t>(static_cast<std::int64_t>(_nextAudioEndIndex) + delta);
        }
        _avApplied = next;
        _avGeneration = gen;
        if (std::holds_alternative<AvApplied>(fitted))
        {
            _av->markApplied(gen, next);
        }
        else
        {
            _av->markFailed(gen, std::get<std::string>(fitted), next);
        }
        _avVideoGauge->set(next.videoMs);
        _avAudioGauge->set(next.audioMs);
        if (!(next == previous))
        {
            log::info("av_delay_applied",
                {
                    {"channel_index", _cfg.index},
                    {"channel_label", _cfg.label},
                    {"direction", "input"},
                    {"video_delay_ms", requested.videoMs},
                    {"audio_delay_ms", requested.audioMs},
                    {"video_frames", next.videoFrames},
                    {"audio_samples", next.audioSamples},
                });
        }
    }

    std::uint64_t InputChannel::frameTimestampTai(dl::VideoFrameView const& video)
    {
        if (_useHardwareTimestamps.load() && video.hasHardwareTimestamp && _hwCalibrator.isCalibrated())
        {
            return _hwCalibrator.toTai(video.hardwareTimestampNs);
        }
        return util::taiNowNs();
    }

    void InputChannel::handleFrame(dl::VideoFrameView const& video, dl::AudioPacketView const* audio)
    {
        auto const callbackStart = util::taiNowNs();

        // §3.6: signal loss → standby, no grain committed (ring gap).
        if (video.hasNoInputSource)
        {
            std::uint64_t expected = 0;
            if (_signalLossSinceTai.compare_exchange_strong(expected, callbackStart))
            {
                _signalLostTotal->inc();
                log::warn("signal_lost", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}});
                setState(State::Degraded);
            }
            _status.signalLocked.store(false);
            if (_pairer && _writersValid.load(std::memory_order_acquire))
            {
                // A fill still waiting for its key is written now.
                std::shared_lock lock{_writerMutex, std::try_to_lock};
                if (lock.owns_lock())
                {
                    _pairer->flushPendingFill();
                }
            }
            return;
        }
        if (_signalLossSinceTai.exchange(0) != 0)
        {
            log::info("signal_restored", {{"channel_index", _cfg.index}, {"channel_label", _cfg.label}});
            _audioIndexValid = false;
            _frameIndex.reset();
        }
        _status.signalLocked.store(true);
        if (_status.state.load() == State::Degraded)
        {
            setState(State::Healthy);
        }

        if (!_writersValid.load(std::memory_order_acquire))
        {
            return; // format change in progress (§3.8), or every MXL leg is disabled
        }
        // The hot path must never block behind the format-change path.
        std::shared_lock lock{_writerMutex, std::try_to_lock};
        if (!lock.owns_lock())
        {
            return;
        }

        if (_av->generation() != _avGeneration)
        {
            applyAvDelay();
        }

        auto const tai = frameTimestampTai(video);
        // The frame's start (util/interlace.hpp): the frame arrives once it
        // is complete, one frame period after it started, and MXL stamps a
        // grain with the time of its start. Its audio packet holds the
        // samples of the same frame and is stamped on the same frame below,
        // so picture and sound of one instant carry the same TAI time.
        // Before 1.0.8-lm.7 a progressive frame took the grain of its
        // arrival time (one frame late) while its audio ended at the arrival
        // time: the sound was up to one frame early, depending on the phase
        // of the SDI frames against the TAI grid.
        // Interlaced (util/interlace.hpp): the first field of frame k goes to
        // grain 2k, the second to 2k + 1.
        bool const fields = _currentMode.interlaced;
        mxlRational const frameRate{_currentMode.rateNumerator, _currentMode.rateDenominator};
        // Steady (§3.5, util/frameindex.hpp): the index after the previous
        // frame's unless the frame really slipped against the TAI grid.
        auto const indexed = _frameIndex.next(frameRate, tai);
        auto const frameIndex = indexed.index;
        // A slip: one or two indexes skipped are filled with this frame (a
        // repeated picture and sound, never an invalid grain); a repeated
        // index drops the frame and its sound.
        constexpr std::int64_t kMaxFilledFrames = 2;
        bool const repeated = indexed.kind == util::FrameIndexTracker::Kind::Slip && indexed.step <= 0;
        std::uint64_t const fillFrames =
            indexed.kind == util::FrameIndexTracker::Kind::Slip && indexed.step > 1 && indexed.step <= 1 + kMaxFilledFrames
                ? static_cast<std::uint64_t>(indexed.step - 1)
                : 0;
        if (indexed.kind == util::FrameIndexTracker::Kind::Slip)
        {
            (repeated ? _slipsRepeated : _slipsSkipped)->inc();
            log::warn("input_frame_slip",
                {
                    {"channel_index", _cfg.index},
                    {"step", indexed.step},
                    {"frame_index", frameIndex},
                    {"filled", fillFrames},
                });
        }
        std::uint64_t grainIndex = fields ? 2 * frameIndex : frameIndex; // interlaced: the first field's grain
        // A/V sync (§3.11): the video stamped later by whole frames (both
        // fields of an interlaced frame). Fill+key and ANC follow this index.
        grainIndex += static_cast<std::uint64_t>(_avApplied.videoGrains);

        if (!_videoWriter)
        {
            _framesTotal->inc();
            _status.framesTotal.fetch_add(1);
            _status.lastFrameTaiNs.store(tai);
        }
        else if (_pairer)
        {
            // Fill+key (§3.3): written with its key by whichever capture
            // arrives second (composeFillKey).
            FillKeyPairer::Fill fill;
            fill.bytes = video.bytes;
            fill.rowBytes = video.rowBytes;
            fill.width = video.width;
            fill.height = video.height;
            fill.stamp.arrivalNs = callbackStart;
            fill.stamp.hasHardware = video.hasHardwareTimestamp;
            fill.stamp.hardwareNs = video.hardwareTimestampNs;
            fill.grainIndex = grainIndex;
            fill.tai = tai;
            if (video.bytes != nullptr)
            {
                _pairer->onFill(fill);
            }
            _framesTotal->inc();
            _status.framesTotal.fetch_add(1);
        }
        else if (_videoGrainEnd != 0 && grainIndex < _videoGrainEnd)
        {
            // The video delay shrank (§3.11): this frame's grains are
            // already written; the picture holds until the index passes them.
            _framesTotal->inc();
            _status.framesTotal.fetch_add(1);
        }
        else
        {
        // Video grain (§2.3): one memcpy for v210; expansion for 8-bit.
        // Interlaced: two field grains, each from every second frame line.
        auto const commitStart = util::taiNowNs();
        mxlStatus status;
        std::uint8_t const* frame = video.bytes;
        std::size_t frameRowBytes = video.rowBytes;
        if (_cfg.pixelFormat == config::PixelFormat::YUV8)
        {
            auto const dstRowBytes = util::v210RowBytes(video.width);
            _conversionBuffer.resize(static_cast<std::size_t>(dstRowBytes) * video.height);
            util::expandUyvyToV210(video.bytes, video.rowBytes, _conversionBuffer.data(), dstRowBytes, video.width, video.height);
            frame = _conversionBuffer.data();
            frameRowBytes = dstRowBytes;
        }
        std::uint64_t const grainsPerFrame = fields ? 2 : 1;
        _videoWriter->setFrameArrival(callbackStart);
        auto writeAt = [&](std::uint64_t index) {
            if (fields)
            {
                auto const first = util::fieldParity(index, _currentMode.bottomFieldFirst);
                auto st = _videoWriter->writeField(index, frame, frameRowBytes, video.height, first);
                if (st == MXL_STATUS_OK)
                {
                    st = _videoWriter->writeField(index + 1, frame, frameRowBytes, video.height, first ^ 1U);
                }
                return st;
            }
            return _videoWriter->writeFrame(index, frame, frameRowBytes * video.height);
        };
        // The skipped slots first (forward only: never below what is written).
        std::uint64_t grains = 0;
        status = MXL_STATUS_OK;
        for (std::uint64_t f = fillFrames; f > 0 && status == MXL_STATUS_OK; --f)
        {
            auto const fillIndex = grainIndex - f * grainsPerFrame;
            if (_videoGrainEnd == 0 || fillIndex >= _videoGrainEnd)
            {
                status = writeAt(fillIndex);
                grains += status == MXL_STATUS_OK ? grainsPerFrame : 0;
            }
        }
        if (status == MXL_STATUS_OK)
        {
            status = writeAt(grainIndex);
        }

        if (status == MXL_STATUS_OK)
        {
            grains += grainsPerFrame;
            auto const commitEnd = util::taiNowNs();
            _commitLatency->observe(static_cast<double>(commitEnd - commitStart) / 1e9);
            _grainsCommitted->inc(static_cast<double>(grains));
            _grainsWrittenBytes->inc(static_cast<double>(grains * _videoWriter->grainPayloadSize()));
            _status.grainsCommitted.fetch_add(grains);
            _status.lastFrameTaiNs.store(tai);
            _headIndexGauge->set(static_cast<double>(grainIndex + grainsPerFrame - 1));
            _videoGrainEnd = grainIndex + grainsPerFrame;
        }
        else
        {
            _framesDropped->inc();
            _status.framesDropped.fetch_add(1);
        }
        _framesTotal->inc();
        _status.framesTotal.fetch_add(1);
        }

        // Audio (§3.4): deinterleave + float conversion into each mapped flow.
        if (audio != nullptr && !_audioFlows.empty() && !repeated)
        {
            // The packet's samples are those of this frame: they end at the
            // sample index of the frame after it (the TAI grid of the video,
            // util/audioconv.hpp), as an output plays them with the frame.
            // A/V sync (§3.11): the audio stamped later by its delay.
            auto const nowEnd = util::audioSampleIndexOfFrame(frameRate, frameIndex + 1) + static_cast<std::uint64_t>(_avApplied.audioSamples);
            // The packets continue one another; when the frames slip against
            // the TAI grid (a frame repeated or skipped: an input not locked
            // to the TAI clock), the audio follows the video at once.
            auto const halfFrame = (util::audioSampleIndexOfFrame(frameRate, frameIndex + 1) - util::audioSampleIndexOfFrame(frameRate, frameIndex)) / 2;
            auto const deckChannels = static_cast<std::size_t>(_cfg.audioChannelCount);
            auto writeAudio = [&](std::uint64_t endIndex) {
                for (auto& afw : _audioFlows)
                {
                    if (!afw.writer)
                    {
                        continue;
                    }
                    auto const audioStatus = afw.writer->writeSamples(endIndex, audio->bytes, audio->sampleFrames, deckChannels,
                        afw.cfg.deckLinkChannels, _cfg.audioSampleType);
                    if (audioStatus != MXL_STATUS_OK)
                    {
                        log::debug("audio_write_failed",
                            {
                                {"channel_index", _cfg.index},
                                {"audio_flow_index", afw.cfg.index},
                                {"status", static_cast<int>(audioStatus)},
                            });
                    }
                }
            };
            if (!_audioIndexValid)
            {
                _nextAudioEndIndex = nowEnd;
                _audioIndexValid = true;
            }
            else
            {
                // The frames filled into skipped slots (§3.5) carry this
                // packet too: the sound continues without a hole.
                for (std::uint64_t f = 0; f < fillFrames; ++f)
                {
                    _nextAudioEndIndex += audio->sampleFrames;
                    writeAudio(_nextAudioEndIndex);
                }
                _nextAudioEndIndex += audio->sampleFrames;
                // Resync when the packets drift from the frame's samples by
                // half a frame or more (§3.4: no rate compensation, but
                // discontinuities heal; 29.97: packets of 1601/1602 samples
                // differ from the grid by a sample or two).
                auto const drift = _nextAudioEndIndex > nowEnd ? _nextAudioEndIndex - nowEnd : nowEnd - _nextAudioEndIndex;
                if (drift >= halfFrame)
                {
                    log::warn("audio_index_resync",
                        {
                            {"channel_index", _cfg.index},
                            {"drift_samples", drift},
                        });
                    _nextAudioEndIndex = nowEnd;
                }
            }
            writeAudio(_nextAudioEndIndex);
        }

        // ANC (§2.3): RFC 8331 grain aligned with the video grain index.
        // Interlaced: each field's packets at its field's grain, RFC 8331 F
        // = field 1 / field 2 (when only one field has packets, the other
        // gets an empty grain; a frame without packets writes none).
        if (_cfg.ancEnable && _ancWriter && !video.ancPackets.empty())
        {
            auto writeAnc = [this](std::uint64_t index, std::vector<util::AncPacket> const& packets, std::uint8_t field) {
                auto const ancStatus = _ancWriter->writePackets(index, packets, field);
                if (ancStatus != MXL_STATUS_OK)
                {
                    log::debug("anc_write_failed", {{"channel_index", _cfg.index}, {"status", static_cast<int>(ancStatus)}});
                }
            };
            if (fields)
            {
                std::vector<util::AncPacket> perField[2];
                for (auto const& p : video.ancPackets)
                {
                    perField[util::ancLineInSecondField(_currentMode.height, p.lineNumber) ? 1 : 0].push_back(p);
                }
                writeAnc(grainIndex, perField[0], util::kAncField1);
                writeAnc(grainIndex + 1, perField[1], util::kAncField2);
            }
            else
            {
                writeAnc(grainIndex, video.ancPackets, util::kAncFieldProgressive);
            }
        }

        _callbackDuration->observe(static_cast<double>(util::taiNowNs() - callbackStart) / 1e9);
    }

    void InputChannel::handleKeyFrame(dl::VideoFrameView const& video)
    {
        auto const now = util::taiNowNs();
        _lastKeyFrameNs.store(now);
        bool const hasSignal = !video.hasNoInputSource && video.bytes != nullptr;
        _status.keySignalLocked.store(hasSignal && video.width == _keyExpectWidth.load() && video.height == _keyExpectHeight.load());
        if (!_writersValid.load(std::memory_order_acquire))
        {
            return;
        }
        std::shared_lock lock{_writerMutex, std::try_to_lock};
        if (!lock.owns_lock())
        {
            return;
        }
        FrameStamp stamp;
        stamp.arrivalNs = now;
        stamp.hasHardware = video.hasHardwareTimestamp;
        stamp.hardwareNs = video.hardwareTimestampNs;
        _pairer->onKey(video.bytes, video.rowBytes, video.width, video.height, stamp, hasSignal);
    }

    void InputChannel::composeFillKey(FillKeyPairer::Fill const& fill, FillKeyPairer::Key const* key)
    {
        if (!_videoWriter)
        {
            return;
        }
        bool const keyOk = key != nullptr && key->valid && key->width == fill.width && key->height == fill.height;
        if (!keyOk)
        {
            // No key in time, no key signal, or a key in another format: the
            // graphic goes transparent rather than a full-frame fill on air.
            _keyMissingTotal->inc();
            _status.keyMissing.fetch_add(1);
            log::debug("key_missing",
                {
                    {"channel_index", _cfg.index},
                    {"grain_index", fill.grainIndex},
                    {"reason", key == nullptr ? "no key frame in time" : (!key->valid ? "no key signal" : "key in another format")},
                });
        }
        // Premultiplied flow: the fill goes through as it comes. Without its
        // key it is written black, since a premultiplied fill over a
        // transparent key would add to what is behind it.
        bool const unpremultiply = keyOk && _cfg.unpremultipliesFill();
        bool const blackFill = !keyOk && _cfg.isPremultipliedFlow();

        // Frame lines first, first + step, ... into one grain.
        auto writeLines = [&](std::uint64_t grainIndex, std::uint32_t first, std::uint32_t step) {
            return _videoWriter->writeGrain(grainIndex, [&](mxlbridge::VideoWriter::GrainPlanes const& p) {
                std::uint32_t const lines = fill.height > first ? (fill.height - first + step - 1) / step : 0;
                std::uint32_t const rows = std::min(p.rows, lines);
                std::size_t const fillCopy = std::min(fill.rowBytes, p.fillRowBytes);
                for (std::uint32_t r = 0; r < rows; ++r)
                {
                    std::size_t const line = first + static_cast<std::size_t>(r) * step;
                    std::uint8_t const* src = fill.bytes + line * fill.rowBytes;
                    std::uint8_t* dstFill = p.fill + r * p.fillRowBytes;
                    std::uint16_t const* k = keyOk ? key->samples.data() + line * key->stride : nullptr;
                    if (unpremultiply)
                    {
                        util::unpremultiplyV210Row(src, k, fill.width, dstFill);
                    }
                    else if (blackFill)
                    {
                        util::blackV210Row(fill.width, dstFill);
                    }
                    else
                    {
                        std::memcpy(dstFill, src, fillCopy);
                    }
                    if (p.key != nullptr)
                    {
                        std::uint8_t* dstKey = p.key + r * p.keyRowBytes;
                        if (k != nullptr)
                        {
                            util::packAlpha10(k, fill.width, dstKey);
                        }
                        else
                        {
                            std::memcpy(dstKey, _transparentKeyRow.data(), std::min(p.keyRowBytes, _transparentKeyRow.size()));
                        }
                    }
                }
            });
        };

        auto const commitStart = util::taiNowNs();
        mxlStatus status;
        std::uint64_t grains = 1;
        _videoWriter->setFrameArrival(fill.stamp.arrivalNs);
        if (_writerInterlaced)
        {
            // Both planes of each field (util/interlace.hpp).
            grains = 2;
            auto const first = util::fieldParity(fill.grainIndex, _writerBottomFieldFirst);
            status = writeLines(fill.grainIndex, first, 2);
            if (status == MXL_STATUS_OK)
            {
                status = writeLines(fill.grainIndex + 1, first ^ 1U, 2);
            }
        }
        else
        {
            status = writeLines(fill.grainIndex, 0, 1);
        }

        if (status == MXL_STATUS_OK)
        {
            _commitLatency->observe(static_cast<double>(util::taiNowNs() - commitStart) / 1e9);
            _grainsCommitted->inc(static_cast<double>(grains));
            _grainsWrittenBytes->inc(static_cast<double>(grains * _videoWriter->grainPayloadSize()));
            _status.grainsCommitted.fetch_add(grains);
            _status.lastFrameTaiNs.store(fill.tai);
            _headIndexGauge->set(static_cast<double>(fill.grainIndex + grains - 1));
        }
        else
        {
            _framesDropped->inc();
            _status.framesDropped.fetch_add(1);
        }
    }

    void InputChannel::handleFormatChange(dl::FormatChange const& fc)
    {
        log::info("format_change_detected",
            {
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"new_mode", fc.newMode.name},
            });
        _formatChangesTotal->inc();
        // Grains stop flowing immediately; the supervisor thread executes the
        // flow swap (§3.8) outside the SDK callback.
        _writersValid.store(false, std::memory_order_release);
        std::lock_guard const lock{_formatChangeMutex};
        _pendingFormatChange = fc;
    }

    void InputChannel::performFormatChange()
    {
        dl::FormatChange fc;
        {
            std::lock_guard const lock{_formatChangeMutex};
            if (!_pendingFormatChange)
            {
                return;
            }
            fc = *_pendingFormatChange;
            _pendingFormatChange.reset();
        }

        setState(State::Degraded);

        // §3.2: re-enable sequence on the capture side.
        if (auto const err = _capture->changeMode(fc.newMode))
        {
            log::error("format_change_reenable_failed", {{"channel_index", _cfg.index}, {"details", *err}});
            tearDownStreaming();
            return; // supervisor loop re-runs bringUp with backoff
        }
        if (_keyCapture)
        {
            // The key follows the fill's mode.
            if (auto const err = _keyCapture->changeMode(fc.newMode))
            {
                log::warn("key_capture_mode_change_failed", {{"channel_index", _cfg.index}, {"details", *err}});
                closeKeyCapture();
                _keyRetryAtNs = 0; // the supervisor opens it again in the new mode
            }
        }
        _currentMode = fc.newMode;
        _status.setActiveModeName(_currentMode.name);

        // §3.8: release writers, grace period, then a new flow UUID.
        destroyWriters();
        std::this_thread::sleep_for(kFormatChangeGrace);

        ++_formatChangeCounter;
        auto const signature = fc.newMode.name + "#" + std::to_string(_formatChangeCounter);
        auto const newVideoId = util::deriveUuid(_cfg.videoFlowId, signature);
        std::vector<util::Uuid> newAudioIds;
        newAudioIds.reserve(_cfg.audioFlows.size());
        for (auto const& af : _cfg.audioFlows)
        {
            newAudioIds.push_back(util::deriveUuid(af.flowId, signature));
        }
        auto const newAncId = _cfg.ancFlowId ? std::make_optional(util::deriveUuid(*_cfg.ancFlowId, signature)) : std::nullopt;

        try
        {
            createWriters(fc.newMode, newVideoId, newAudioIds, newAncId);
        }
        catch (std::exception const& e)
        {
            log::error("format_change_writer_recreate_failed", {{"channel_index", _cfg.index}, {"details", e.what()}});
            tearDownStreaming();
            return;
        }

        _audioIndexValid = false;
        _frameIndex.reset();
        _status.setActiveVideoFlowId(newVideoId.toString());

        if (_runtimeFlows)
        {
            RuntimeFlows flows;
            flows.videoId = newVideoId.toString();
            flows.mode = fc.newMode;
            flows.audioIds.reserve(newAudioIds.size());
            for (std::size_t i = 0; i < newAudioIds.size() && i < _cfg.audioFlows.size(); ++i)
            {
                flows.audioIds.emplace_back(_cfg.audioFlows[i].index, newAudioIds[i].toString());
            }
            if (newAncId)
            {
                flows.ancId = newAncId->toString();
            }
            _runtimeFlows(_cfg.index, flows);
        }

        // §3.8: the new flow UUID is announced via a structured log event and
        // the mxl_active_video_flow_id info metric (see health.cpp).
        log::info("video_flow_replaced",
            {
                {"channel_index", _cfg.index},
                {"channel_label", _cfg.label},
                {"video_mode", fc.newMode.name},
                {"flow_id", newVideoId.toString()},
                {"previous_flow_id", _cfg.videoFlowId.toString()},
            });
        setState(State::Healthy);
    }

    void InputChannel::setRuntimeFlowsHandler(std::function<void(int, RuntimeFlows const&)> handler)
    {
        _runtimeFlows = std::move(handler);
    }

    void InputChannel::housekeeping()
    {
        if (_cfg.isFillKey())
        {
            // No key frame for a while (key capture down): no key signal.
            if (util::taiNowNs() - _lastKeyFrameNs.load() > kKeyStaleNs)
            {
                _status.keySignalLocked.store(false);
            }
            _keyLockGauge->set(_status.keySignalLocked.load() ? 1.0 : 0.0);
        }
        if (!_streamingUp.load() || !_capture)
        {
            return;
        }
        _signalLockGauge->set(_capture->signalLocked() ? 1.0 : 0.0);

        // §3.5: rolling recalibration every 10 s; the rate tracked, the
        // offset error slewed out (never stepped below 50 ms).
        if (_useHardwareTimestamps.load())
        {
            auto const now = util::taiNowNs();
            if (_hwCalibrator.needsRecalibration(now))
            {
                if (auto const hwNow = _capture->hardwareClockNowNs())
                {
                    if (auto const error = _hwCalibrator.calibrate(*hwNow, util::taiNowNs()))
                    {
                        _hwClockCorrectionGauge->set(static_cast<double>(*error));
                    }
                    _hwClockRateGauge->set(_hwCalibrator.ratePpm());
                }
            }
        }
    }
}
