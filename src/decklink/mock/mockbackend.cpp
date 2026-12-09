// SPDX-License-Identifier: MIT
// Deterministic software DeckLink card for tests/CI (IMPLEMENTATION_PLAN.md
// §4). Enabled with MXL_DECKLINK_BACKEND=mock. Generates SMPTE-style bars in
// v210 with a frame counter and a 1 kHz tone, paced by CLOCK_TAI; playback
// consumes scheduled frames at rate and reports completions.
//
// Fault injection (read from the environment at backend creation):
//   MOCK_SUBDEVICE_COUNT             number of sub-devices (default 4)
//   MOCK_SIGNAL_LOSS_AFTER_FRAMES    frames until hasNoInputSource is raised
//   MOCK_SIGNAL_LOSS_DURATION_FRAMES how long the outage lasts (default 50)
//   MOCK_FORMAT_CHANGE_AFTER_FRAMES  frames until a format change to
//                                    MOCK_FORMAT_CHANGE_MODE (default HD720p50)
//   MOCK_KEY_SUBDEVICES              comma-separated sub-device indexes
//                                    whose capture is a key (fill+key,
//                                    §3.3) instead of bars: see renderKey
//   MOCK_KEY_LOSS_AFTER_FRAMES       key sub-devices: frames until the key
//                                    has no signal (the MOCK_SIGNAL_LOSS_*
//                                    options do not apply to them)
//   MOCK_KEY_LOSS_DURATION_FRAMES    how long (default 50)
//   MOCK_PLAYBACK_FRAME_FILE         playback writes every 25th scheduled
//                                    frame's bytes to this file (replaced
//                                    atomically), so a lab run can check
//                                    what an output plays
//   MOCK_PLAYBACK_AUDIO_FILE         playback writes every 25th audio block
//                                    (interleaved PCM as scheduled) to this
//                                    file, replaced atomically
//   MOCK_AUDIO_PATTERN=index         capture writes, instead of the tone, a
//                                    marker per channel and sample: 32-bit
//                                    (id << 24) | ((sample & 0xfff) << 12),
//                                    id = sub-device × 32 + channel + 1
//                                    (7 bits), sample = the TAI sample index
//                                    (frame start × 48 kHz + position), so a
//                                    test can tell which input channel an
//                                    output channel plays and at which time
//
// Interlaced modes: the counter band of the odd frame lines is mid grey, so
// each field can be told apart in the MXL grains.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "config/videomodes.hpp"
#include "decklink/device.hpp"
#include "util/logging.hpp"
#include "util/taiclock.hpp"
#include "util/threading.hpp"
#include "util/v210.hpp"

namespace mxldl::dl
{
    namespace
    {
        struct MockOptions
        {
            int subDeviceCount = 4;
            std::int64_t signalLossAfterFrames = -1;
            std::int64_t signalLossDurationFrames = 50;
            std::int64_t formatChangeAfterFrames = -1;
            std::string formatChangeMode = "HD720p50";
            std::string playbackFrameFile;
            std::string playbackAudioFile;
            bool audioPatternIndex = false;
            int subDeviceIndex = 0; // set per sub-device
            std::vector<int> keySubDevices;
            std::int64_t keyLossAfterFrames = -1;
            std::int64_t keyLossDurationFrames = 50;
        };

        MockOptions readOptions(config::EnvReader const& env)
        {
            MockOptions opt;
            auto readInt = [&env](char const* name, std::int64_t fallback) {
                auto const v = env(name);
                if (!v || v->empty())
                {
                    return fallback;
                }
                return static_cast<std::int64_t>(std::stoll(*v));
            };
            opt.subDeviceCount = static_cast<int>(readInt("MOCK_SUBDEVICE_COUNT", 4));
            opt.signalLossAfterFrames = readInt("MOCK_SIGNAL_LOSS_AFTER_FRAMES", -1);
            opt.signalLossDurationFrames = readInt("MOCK_SIGNAL_LOSS_DURATION_FRAMES", 50);
            opt.formatChangeAfterFrames = readInt("MOCK_FORMAT_CHANGE_AFTER_FRAMES", -1);
            if (auto const v = env("MOCK_FORMAT_CHANGE_MODE"); v && !v->empty())
            {
                opt.formatChangeMode = *v;
            }
            if (auto const v = env("MOCK_PLAYBACK_FRAME_FILE"); v && !v->empty())
            {
                opt.playbackFrameFile = *v;
            }
            if (auto const v = env("MOCK_PLAYBACK_AUDIO_FILE"); v && !v->empty())
            {
                opt.playbackAudioFile = *v;
            }
            if (auto const v = env("MOCK_AUDIO_PATTERN"); v && *v == "index")
            {
                opt.audioPatternIndex = true;
            }
            if (auto const v = env("MOCK_KEY_SUBDEVICES"); v && !v->empty())
            {
                std::size_t pos = 0;
                while (pos <= v->size())
                {
                    auto const comma = v->find(',', pos);
                    auto const item = v->substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                    if (!item.empty())
                    {
                        opt.keySubDevices.push_back(std::stoi(item));
                    }
                    if (comma == std::string::npos)
                    {
                        break;
                    }
                    pos = comma + 1;
                }
            }
            opt.keyLossAfterFrames = readInt("MOCK_KEY_LOSS_AFTER_FRAMES", -1);
            opt.keyLossDurationFrames = readInt("MOCK_KEY_LOSS_DURATION_FRAMES", 50);
            return opt;
        }

        /// Fills a v210 frame with 8 vertical color bars plus a moving
        /// counter band encoded in the luma of the last 32 rows. Interlaced:
        /// the odd lines' band is mid grey (luma 512).
        void renderBars(std::vector<std::uint8_t>& frame, std::uint32_t width, std::uint32_t height, std::size_t rowBytes, std::uint64_t counter,
            bool interlaced)
        {
            struct YCbCr
            {
                std::uint16_t y, cb, cr;
            };
            // 75% SMPTE bars (10-bit BT.709 levels).
            static constexpr YCbCr kBars[8] = {
                {721, 512, 512}, // white 75%
                {646, 176, 543}, // yellow
                {525, 625, 176}, // cyan
                {450, 289, 208}, // green
                {335, 735, 816}, // magenta
                {260, 399, 848}, // red
                {139, 848, 481}, // blue
                {64, 512, 512}, // black
            };

            frame.assign(rowBytes * height, 0);
            std::uint32_t const counterBandStart = height > 32 ? height - 32 : 0;

            for (std::uint32_t y = 0; y < height; ++y)
            {
                // The bars' rows are all alike: the first one is drawn, the
                // others copied (1080p: ~0.5 ms instead of ~9 ms after the
                // frame's edge, which delayed every frame's delivery).
                if (y > 0 && y < counterBandStart)
                {
                    std::memcpy(frame.data() + static_cast<std::size_t>(y) * rowBytes, frame.data(), rowBytes);
                    continue;
                }
                auto* row = reinterpret_cast<std::uint32_t*>(frame.data() + static_cast<std::size_t>(y) * rowBytes);
                std::uint32_t word = 0;
                // Component sequence Cb Y Cr Y Cb Y Cr Y…, 3 components/word.
                std::uint32_t const totalComponents = width * 2;
                std::uint32_t componentIdx = 0;
                std::uint32_t wordIdx = 0;
                std::uint32_t accum = 0;
                std::uint32_t accumCount = 0;
                while (componentIdx < totalComponents)
                {
                    std::uint32_t const pixel = componentIdx / 2;
                    auto const& bar = kBars[(pixel * 8) / width];
                    std::uint16_t component;
                    if (componentIdx % 2 == 1)
                    {
                        // Luma; encode the counter as alternating stripes in
                        // the bottom band so tests can assert frame advance.
                        if (y >= counterBandStart && interlaced && (y & 1U) != 0)
                        {
                            component = 512;
                        }
                        else if (y >= counterBandStart)
                        {
                            bool const bit = ((pixel / 16) + counter) % 2 == 0;
                            component = bit ? 940 : 64;
                        }
                        else
                        {
                            component = bar.y;
                        }
                    }
                    else
                    {
                        component = (componentIdx % 4 == 0) ? bar.cb : bar.cr;
                    }
                    accum |= static_cast<std::uint32_t>(component & 0x3ff) << (10 * accumCount);
                    ++accumCount;
                    if (accumCount == 3)
                    {
                        row[wordIdx++] = accum;
                        accum = 0;
                        accumCount = 0;
                    }
                    ++componentIdx;
                }
                if (accumCount != 0)
                {
                    row[wordIdx] = accum;
                }
                (void)word;
            }
        }

        /// A key (fill+key, §3.3) in v210, luma = key, chroma 512: a box of a
        /// quarter of the width over rows height/4 .. height/2 (luma 940,
        /// opaque) that moves 8 pixels right per frame (x = 8 × counter
        /// modulo width − box), a band over rows 3 height/4 .. 7 height/8
        /// at 502 (α = 0.5), and 64 (transparent) elsewhere.
        void renderKey(std::vector<std::uint8_t>& frame, std::uint32_t width, std::uint32_t height, std::size_t rowBytes, std::uint64_t counter)
        {
            frame.assign(rowBytes * height, 0);
            std::uint32_t const boxW = width / 4;
            std::uint32_t const boxX = static_cast<std::uint32_t>((counter * 8) % (width - boxW));
            std::vector<std::uint16_t> components(static_cast<std::size_t>(width) * 2 + 6, 512);
            for (std::uint32_t y = 0; y < height; ++y)
            {
                bool const boxRow = y >= height / 4 && y < height / 2;
                bool const bandRow = y >= height * 3 / 4 && y < height * 7 / 8;
                for (std::uint32_t x = 0; x < width; ++x)
                {
                    std::uint16_t luma = 64;
                    if (bandRow)
                    {
                        luma = 502;
                    }
                    else if (boxRow && x >= boxX && x < boxX + boxW)
                    {
                        luma = 940;
                    }
                    components[2 * x + 1] = luma; // Cb Y Cr Y ...
                }
                auto* row = frame.data() + static_cast<std::size_t>(y) * rowBytes;
                for (std::uint32_t c = 0, w = 0; c < width * 2; c += 3, ++w)
                {
                    std::uint32_t const word = (components[c] & 0x3ffU) | ((components[c + 1] & 0x3ffU) << 10) | ((components[c + 2] & 0x3ffU) << 20);
                    std::memcpy(row + static_cast<std::size_t>(w) * 4, &word, 4);
                }
            }
        }

        /// Live status shared between a sub-device and its active capture
        /// session so the Card tab shows real values for the mock too.
        struct MockSharedStatus
        {
            std::atomic<bool> signalLocked{false};
            std::atomic<std::uint32_t> currentModeBmd{0};
            std::atomic<bool> capturing{false};
            std::atomic<bool> playing{false};
            // SDI output signalling: the driver default of the card on small
            // (Level B, dual link) until a channel sets it.
            std::atomic<bool> levelA{false};
            std::atomic<bool> singleLink{false};
        };

        // ------------------------------------------------------------------
        class MockCaptureSession final : public ICaptureSession
        {
        public:
            MockCaptureSession(MockOptions options, std::shared_ptr<MockSharedStatus> shared, bool keySource)
                : _options(std::move(options))
                , _shared(std::move(shared))
                , _keySource(keySource)
            {
                if (_keySource)
                {
                    _options.signalLossAfterFrames = _options.keyLossAfterFrames;
                    _options.signalLossDurationFrames = _options.keyLossDurationFrames;
                }
            }

            ~MockCaptureSession() override
            {
                disable();
            }

            std::optional<std::string> enable(Params const& params, CaptureCallbacks callbacks) override
            {
                _params = params;
                _callbacks = std::move(callbacks);
                return std::nullopt;
            }

            std::optional<std::string> start() override
            {
                bool expected = false;
                if (!_running.compare_exchange_strong(expected, true))
                {
                    return std::nullopt;
                }
                if (_shared)
                {
                    _shared->capturing.store(true);
                    _shared->currentModeBmd.store(_params.mode.bmdDisplayMode);
                }
                _thread = std::thread([this] {
                    generatorLoop();
                });
                return std::nullopt;
            }

            void stop() override
            {
                _running.store(false);
                if (_thread.joinable())
                {
                    _thread.join();
                }
                if (_shared)
                {
                    _shared->capturing.store(false);
                    _shared->signalLocked.store(false);
                }
            }

            void resetStreams() override
            {
                _resets.fetch_add(1);
            }

            std::optional<std::string> changeMode(config::VideoMode const& mode) override
            {
                std::lock_guard const lock{_modeMutex};
                _params.mode = mode;
                _modeChanged.store(true);
                if (_shared)
                {
                    _shared->currentModeBmd.store(mode.bmdDisplayMode);
                }
                return std::nullopt;
            }

            void disable() override
            {
                stop();
            }

            bool signalLocked() override
            {
                return !_inSignalLoss.load();
            }

            std::optional<std::uint64_t> hardwareClockNowNs() override
            {
                // The mock hardware clock is CLOCK_TAI shifted by a constant,
                // so hardware-timestamp calibration is exercised for real.
                return util::taiNowNs() - kHardwareClockOffsetNs;
            }

        private:
            static constexpr std::uint64_t kHardwareClockOffsetNs = 123'456'789'000ULL;

            void generatorLoop()
            {
                util::setThreadName("mock-capture");
                std::uint64_t frameCounter = 0;
                std::uint64_t lastEdge = 0;
                std::vector<std::uint8_t> videoFrame;
                std::vector<std::int32_t> audio32;
                std::vector<std::int16_t> audio16;
                double tonePhase = 0.0;

                while (_running.load())
                {
                    config::VideoMode mode;
                    {
                        std::lock_guard const lock{_modeMutex};
                        mode = _params.mode;
                    }
                    std::size_t const rowBytes =
                        _params.pixelFormat == config::PixelFormat::YUV8 ? mode.width * 2ULL : util::v210RowBytes(mode.width);

                    // Pace to the frame grid of CLOCK_TAI.
                    std::uint64_t const frameDurNs =
                        static_cast<std::uint64_t>(1'000'000'000ULL * mode.rateDenominator / static_cast<std::uint64_t>(mode.rateNumerator));
                    std::uint64_t const now = util::taiNowNs();
                    std::uint64_t const nextEdge = (now / frameDurNs + 1) * frameDurNs;
                    std::uint64_t const sleepNs = nextEdge - now;
                    if (lastEdge != 0 && nextEdge - lastEdge > frameDurNs)
                    {
                        // The previous frame's callback ran past this edge.
                        log::debug("mock_capture_frame_skipped", {{"frames", (nextEdge - lastEdge) / frameDurNs - 1}, {"key", _keySource}});
                    }
                    lastEdge = nextEdge;
                    std::this_thread::sleep_for(std::chrono::nanoseconds(sleepNs));
                    if (!_running.load())
                    {
                        break;
                    }

                    ++frameCounter;

                    // Fault injection: signal loss window.
                    bool signalLost = false;
                    if (_options.signalLossAfterFrames >= 0 && frameCounter > static_cast<std::uint64_t>(_options.signalLossAfterFrames) &&
                        frameCounter <= static_cast<std::uint64_t>(_options.signalLossAfterFrames + _options.signalLossDurationFrames))
                    {
                        signalLost = true;
                    }
                    _inSignalLoss.store(signalLost);
                    if (_shared)
                    {
                        _shared->signalLocked.store(!signalLost);
                    }

                    // Fault injection: format change (fires once).
                    if (_options.formatChangeAfterFrames >= 0 && frameCounter == static_cast<std::uint64_t>(_options.formatChangeAfterFrames) &&
                        _params.enableFormatDetection && _callbacks.onFormatChanged)
                    {
                        auto const newMode = config::lookupVideoMode(_options.formatChangeMode);
                        if (newMode && newMode->bmdDisplayMode != mode.bmdDisplayMode)
                        {
                            FormatChange fc;
                            fc.newMode = *newMode;
                            fc.is10Bit = true;
                            _callbacks.onFormatChanged(fc);
                            continue; // the channel re-enables via changeMode()
                        }
                    }

                    VideoFrameView view;
                    view.width = mode.width;
                    view.height = mode.height;
                    view.rowBytes = rowBytes;
                    view.hasNoInputSource = signalLost;
                    view.hasHardwareTimestamp = true;
                    view.hardwareTimestampNs = nextEdge - kHardwareClockOffsetNs;

                    if (!signalLost)
                    {
                        if (_params.pixelFormat == config::PixelFormat::YUV8)
                        {
                            videoFrame.assign(rowBytes * mode.height, 0x80);
                        }
                        else if (_keySource)
                        {
                            renderKey(videoFrame, mode.width, mode.height, rowBytes, frameCounter);
                        }
                        else
                        {
                            renderBars(videoFrame, mode.width, mode.height, rowBytes, frameCounter, mode.interlaced);
                        }
                        view.bytes = videoFrame.data();

                        if (_params.collectAncPackets)
                        {
                            // One deterministic test packet per frame
                            // (DID/SDID 0x61/0x02 ≈ CEA-708 CDP style).
                            util::AncPacket p;
                            p.did = 0x61;
                            p.sdid = 0x02;
                            p.lineNumber = 9;
                            p.userData = {
                                static_cast<std::uint8_t>(frameCounter & 0xff),
                                static_cast<std::uint8_t>((frameCounter >> 8) & 0xff),
                                0xaa,
                                0x55,
                            };
                            view.ancPackets.push_back(std::move(p));
                        }
                    }

                    // Audio: 1 kHz tone at -18 dBFS, one frame's worth.
                    AudioPacketView audioView;
                    AudioPacketView const* audioPtr = nullptr;
                    if (_params.audioEnable && !signalLost)
                    {
                        std::size_t const samples = static_cast<std::size_t>(
                            48000ULL * mode.rateDenominator / static_cast<std::uint64_t>(mode.rateNumerator));
                        double const amplitude = 0.125; // ≈ -18 dBFS
                        std::size_t const chans = static_cast<std::size_t>(_params.audioChannelCount);
                        if (_options.audioPatternIndex)
                        {
                            // Markers instead of the tone (MOCK_AUDIO_PATTERN=index).
                            std::uint64_t const first = nextEdge / 1000ULL * 48ULL / 1000ULL; // TAI sample index of the frame start
                            audio32.resize(samples * chans);
                            audio16.resize(samples * chans);
                            for (std::size_t i = 0; i < samples; ++i)
                            {
                                auto const pos = static_cast<std::uint32_t>((first + i) & 0xfffU);
                                for (std::size_t c = 0; c < chans; ++c)
                                {
                                    auto const id = static_cast<std::uint32_t>((_options.subDeviceIndex * 32 + static_cast<int>(c) + 1) & 0x7f);
                                    audio32[i * chans + c] = static_cast<std::int32_t>((id << 24) | (pos << 12));
                                    audio16[i * chans + c] = static_cast<std::int16_t>((id << 8) | (pos & 0xffU));
                                }
                            }
                            audioView.bytes = _params.audioSampleType == config::AudioSampleType::Int32 ? static_cast<void const*>(audio32.data())
                                                                                                         : static_cast<void const*>(audio16.data());
                        }
                        else if (_params.audioSampleType == config::AudioSampleType::Int32)
                        {
                            audio32.resize(samples * chans);
                            for (std::size_t i = 0; i < samples; ++i)
                            {
                                auto const v = static_cast<std::int32_t>(amplitude * 2147483647.0 * std::sin(tonePhase));
                                tonePhase += 2.0 * M_PI * 1000.0 / 48000.0;
                                for (std::size_t c = 0; c < chans; ++c)
                                {
                                    audio32[i * chans + c] = v;
                                }
                            }
                            audioView.bytes = audio32.data();
                        }
                        else
                        {
                            audio16.resize(samples * chans);
                            for (std::size_t i = 0; i < samples; ++i)
                            {
                                auto const v = static_cast<std::int16_t>(amplitude * 32767.0 * std::sin(tonePhase));
                                tonePhase += 2.0 * M_PI * 1000.0 / 48000.0;
                                for (std::size_t c = 0; c < chans; ++c)
                                {
                                    audio16[i * chans + c] = v;
                                }
                            }
                            audioView.bytes = audio16.data();
                        }
                        audioView.sampleFrames = samples;
                        audioPtr = &audioView;
                    }

                    if (_callbacks.onFrame)
                    {
                        _callbacks.onFrame(view, audioPtr);
                    }
                }
            }

            MockOptions _options;
            std::shared_ptr<MockSharedStatus> _shared;
            bool _keySource = false;
            Params _params;
            CaptureCallbacks _callbacks;
            std::atomic<bool> _running{false};
            std::atomic<bool> _inSignalLoss{false};
            std::atomic<bool> _modeChanged{false};
            std::atomic<int> _resets{0};
            std::mutex _modeMutex;
            std::thread _thread;
        };

        // ------------------------------------------------------------------
        class MockPlaybackSession final : public IPlaybackSession
        {
        public:
            MockPlaybackSession(std::shared_ptr<MockSharedStatus> shared, std::string frameFile, std::string audioFile = {})
                : _frameFile(std::move(frameFile))
                , _audioFile(std::move(audioFile))
                , _shared(std::move(shared))
            {}

            ~MockPlaybackSession() override
            {
                disable();
            }

            std::optional<std::string> enable(Params const& params, PlaybackCallbacks callbacks) override
            {
                _params = params;
                _callbacks = std::move(callbacks);
                return std::nullopt;
            }

            std::optional<std::uint64_t> scheduleFrame(std::uint8_t const* bytes, std::size_t size, std::int64_t /*displayTime*/,
                std::int64_t /*displayDuration*/, std::int64_t /*timeScale*/) override
            {
                std::uint64_t const id = _nextFrameId.fetch_add(1);
                if (!_frameFile.empty() && id % 25 == 0)
                {
                    auto const tmp = _frameFile + ".tmp";
                    {
                        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                        out.write(reinterpret_cast<char const*>(bytes), static_cast<std::streamsize>(size));
                    }
                    std::rename(tmp.c_str(), _frameFile.c_str());
                }
                _bufferedFrames.fetch_add(1);
                return id;
            }

            std::optional<std::string> scheduleAudio(void const* pcm, std::uint32_t sampleFrames) override
            {
                if (!_audioFile.empty() && pcm != nullptr && _audioBlocks++ % 25 == 24)
                {
                    auto const bytes = static_cast<std::size_t>(sampleFrames) * static_cast<std::size_t>(_params.audioChannelCount) *
                                       (_params.audioSampleType == config::AudioSampleType::Int32 ? 4U : 2U);
                    auto const tmp = _audioFile + ".tmp";
                    {
                        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                        out.write(static_cast<char const*>(pcm), static_cast<std::streamsize>(bytes));
                    }
                    std::rename(tmp.c_str(), _audioFile.c_str());
                }
                _bufferedAudio.fetch_add(sampleFrames);
                return std::nullopt;
            }

            std::optional<std::string> beginAudioPreroll() override
            {
                if (_params.audioEnable && _callbacks.onRenderAudio)
                {
                    _callbacks.onRenderAudio(true);
                }
                return std::nullopt;
            }

            std::optional<std::string> endAudioPreroll() override
            {
                return std::nullopt;
            }

            std::optional<std::string> startPlayback(std::int64_t /*startTime*/, std::int64_t /*timeScale*/) override
            {
                bool expected = false;
                if (!_running.compare_exchange_strong(expected, true))
                {
                    return std::nullopt;
                }
                if (_shared)
                {
                    _shared->playing.store(true);
                }
                _thread = std::thread([this] {
                    playbackLoop();
                });
                return std::nullopt;
            }

            void stopPlayback() override
            {
                bool const wasRunning = _running.exchange(false);
                if (_thread.joinable())
                {
                    _thread.join();
                }
                if (_shared)
                {
                    _shared->playing.store(false);
                }
                if (wasRunning && _callbacks.onPlaybackStopped)
                {
                    _callbacks.onPlaybackStopped();
                }
            }

            void disable() override
            {
                stopPlayback();
            }

            std::uint32_t bufferedVideoFrames() override
            {
                return _bufferedFrames.load();
            }

            std::uint32_t bufferedAudioFrames() override
            {
                return _bufferedAudio.load();
            }

            bool referenceLocked() override
            {
                return true;
            }

        private:
            void playbackLoop()
            {
                util::setThreadName("mock-playback");
                std::uint64_t completedId = 0;
                std::uint64_t const frameDurNs = static_cast<std::uint64_t>(
                    1'000'000'000ULL * _params.mode.rateDenominator / static_cast<std::uint64_t>(_params.mode.rateNumerator));
                std::size_t const samplesPerFrame =
                    static_cast<std::size_t>(48000ULL * _params.mode.rateDenominator / static_cast<std::uint64_t>(_params.mode.rateNumerator));

                while (_running.load())
                {
                    std::uint64_t const now = util::taiNowNs();
                    std::uint64_t const nextEdge = (now / frameDurNs + 1) * frameDurNs;
                    std::this_thread::sleep_for(std::chrono::nanoseconds(nextEdge - now));
                    if (!_running.load())
                    {
                        break;
                    }

                    if (_bufferedFrames.load() > 0)
                    {
                        _bufferedFrames.fetch_sub(1);
                        ++completedId;
                        if (_callbacks.onFrameCompleted)
                        {
                            _callbacks.onFrameCompleted(completedId, CompletionResult::Completed);
                        }
                    }
                    auto const buffered = _bufferedAudio.load();
                    _bufferedAudio.store(buffered > samplesPerFrame ? static_cast<std::uint32_t>(buffered - samplesPerFrame) : 0U);
                    if (_params.audioEnable && _callbacks.onRenderAudio)
                    {
                        _callbacks.onRenderAudio(false);
                    }
                }
            }

            Params _params;
            PlaybackCallbacks _callbacks;
            std::string _frameFile;
            std::string _audioFile;
            std::uint64_t _audioBlocks = 0;
            std::atomic<bool> _running{false};
            std::atomic<std::uint64_t> _nextFrameId{1};
            std::atomic<std::uint32_t> _bufferedFrames{0};
            std::atomic<std::uint32_t> _bufferedAudio{0};
            std::shared_ptr<MockSharedStatus> _shared;
            std::thread _thread;
        };

        // ------------------------------------------------------------------
        class MockSubDevice final : public ISubDevice
        {
        public:
            MockSubDevice(MockOptions options, int index)
                : _options(std::move(options))
                , _shared(std::make_shared<MockSharedStatus>())
            {
                _options.subDeviceIndex = index;
                for (int const k : _options.keySubDevices)
                {
                    _keySource = _keySource || k == index;
                }
                _info.persistentId = 0xa1b2c3d4;
                _info.deviceGroupId = 0xa1b2c3d4;
                _info.displayName = "Mock DeckLink (" + std::to_string(index + 1) + ")";
                _info.modelName = "Mock DeckLink";
                _info.subDeviceIndexOnCard = index;
                _info.supportsInputFormatDetection = true;
                _info.supportsCapture = true;
                _info.supportsPlayback = true;
                _info.hasProfileManager = false;
            }

            [[nodiscard]] SubDeviceInfo const& info() const override
            {
                return _info;
            }

            bool supportsMode(config::VideoMode const& /*mode*/, config::Direction /*direction*/) override
            {
                return true;
            }

            SubDeviceStatus status() override
            {
                SubDeviceStatus s;
                s.inputSignalLocked = _shared->signalLocked.load();
                s.referenceLocked = true;
                s.captureBusy = _shared->capturing.load();
                s.playbackBusy = _shared->playing.load();
                if (auto const bmd = _shared->currentModeBmd.load(); bmd != 0)
                {
                    if (auto const m = config::lookupVideoModeByBmd(bmd))
                    {
                        s.currentInputMode = m->name;
                        if (s.inputSignalLocked)
                        {
                            s.detectedInputMode = m->name;
                        }
                    }
                }
                s.currentInputPixelFormat = "10BitYUV";
                s.pcieLinkWidth = 8;
                s.pcieLinkSpeed = 3;
                s.temperatureC = 42.0;
                s.sdiOutput.smpteLevelA = _shared->levelA.load();
                s.sdiOutput.supportsSmpteLevelA = true;
                s.sdiOutput.output1080pAsPsF = false;
                s.sdiOutput.linkConfiguration = _shared->singleLink.load() ? "single" : "dual";
                return s;
            }

            SdiLevelResult setSdiOutputLevel(config::SdiLevel level, config::VideoMode const& mode) override
            {
                SdiLevelResult r;
                if (level == config::SdiLevel::Driver)
                {
                    r.details = "CHx_SDI_LEVEL=driver: the driver's setting stays";
                    return r;
                }
                _shared->levelA.store(level == config::SdiLevel::A);
                r.applied = true;
                if (level == config::SdiLevel::A && mode.height <= 1080 && !_shared->singleLink.exchange(true))
                {
                    r.linkChanged = true;
                }
                return r;
            }

            std::unique_ptr<ICaptureSession> openCapture() override
            {
                return std::make_unique<MockCaptureSession>(_options, _shared, _keySource);
            }

            std::unique_ptr<IPlaybackSession> openPlayback() override
            {
                return std::make_unique<MockPlaybackSession>(_shared, _options.playbackFrameFile, _options.playbackAudioFile);
            }

        private:
            MockOptions _options;
            std::shared_ptr<MockSharedStatus> _shared;
            bool _keySource = false;
            SubDeviceInfo _info;
        };

        class MockCard final : public ICard
        {
        public:
            explicit MockCard(MockOptions const& options)
                : _displayName("Mock DeckLink")
            {
                for (int i = 0; i < options.subDeviceCount; ++i)
                {
                    _subDevices.push_back(std::make_unique<MockSubDevice>(options, i));
                }
            }

            [[nodiscard]] std::string const& displayName() const override
            {
                return _displayName;
            }

            [[nodiscard]] std::uint32_t persistentId() const override
            {
                return 0xa1b2c3d4;
            }

            [[nodiscard]] std::size_t subDeviceCount() const override
            {
                return _subDevices.size();
            }

            ISubDevice& subDevice(std::size_t index) override
            {
                return *_subDevices.at(index);
            }

            std::optional<std::string> applyProfile(config::CardProfile profile) override
            {
                log::info("card_profile_applied", {{"card", _displayName}, {"profile", config::profileName(profile)}, {"mock", true}});
                return std::nullopt;
            }

            void setCallbacks(CardCallbacks callbacks) override
            {
                _callbacks = std::move(callbacks);
            }

        private:
            std::string _displayName;
            std::vector<std::unique_ptr<MockSubDevice>> _subDevices;
            CardCallbacks _callbacks;
        };

        class MockBackend final : public IBackend
        {
        public:
            explicit MockBackend(MockOptions options)
                : _options(std::move(options))
            {}

            std::variant<std::unique_ptr<ICard>, std::string> openCard(CardSelector const& selector) override
            {
                if (selector.persistentId && *selector.persistentId != 0xa1b2c3d4)
                {
                    char buf[32];
                    ::snprintf(buf, sizeof(buf), "0x%08x", *selector.persistentId);
                    return std::string("no DeckLink card matches MXL_DECKLINK_CARD_ID ") + buf + " (mock card is 0xa1b2c3d4)";
                }
                if (selector.displayName && std::string("Mock DeckLink").rfind(*selector.displayName, 0) != 0)
                {
                    return "no DeckLink card matches MXL_DECKLINK_CARD_NAME '" + *selector.displayName + "'";
                }
                if (selector.index && *selector.index != 0)
                {
                    return "MXL_DECKLINK_CARD_INDEX " + std::to_string(*selector.index) + " out of range (1 mock card)";
                }
                return std::unique_ptr<ICard>(std::make_unique<MockCard>(_options));
            }

        private:
            MockOptions _options;
        };
    }

    std::unique_ptr<IBackend> makeMockBackend(config::EnvReader const& env)
    {
        return std::make_unique<MockBackend>(readOptions(env));
    }
}
