// SPDX-License-Identifier: MIT
#include "channel_manager.hpp"

#include <chrono>
#include <cstdio>
#include <thread>

#include "util/logging.hpp"

namespace mxldl::channel
{
    namespace
    {
        std::string cardIdLabel(dl::ICard const& card)
        {
            char buf[16];
            ::snprintf(buf, sizeof(buf), "0x%08x", card.persistentId());
            return buf;
        }
    }

    ChannelManager::ChannelManager(config::Config const& cfg, dl::ICard& card, mxlbridge::Domain& domain, ops::Registry& metrics)
        : _globalCfg(cfg)
        , _card(card)
        , _domain(domain)
        , _metrics(metrics)
    {
        for (auto const& ch : cfg.channels)
        {
            _entries.emplace(ch.index, Entry{ch, nullptr, nullptr, makeAv(ch), std::make_shared<AudioMapControl>(config::effectiveAudioMap(ch))});
        }
    }

    std::shared_ptr<AvDelayControl> ChannelManager::makeAv(config::ChannelConfig const& ch)
    {
        return std::make_shared<AvDelayControl>(AvDelayMs{ch.avVideoDelayMs, ch.avAudioDelayMs});
    }

    ChannelManager::~ChannelManager()
    {
        stopAll();
    }

    void ChannelManager::startEntry(Entry& entry)
    {
        auto const idLabel = cardIdLabel(_card);
        auto& sub = _card.subDevice(static_cast<std::size_t>(entry.cfg.subdeviceIndex));
        if (entry.cfg.direction == config::Direction::Input)
        {
            dl::ISubDevice* keySub = nullptr;
            if (entry.cfg.isFillKey() && static_cast<std::size_t>(*entry.cfg.keySubdeviceIndex) < _card.subDeviceCount())
            {
                keySub = &_card.subDevice(static_cast<std::size_t>(*entry.cfg.keySubdeviceIndex));
            }
            entry.input = std::make_unique<InputChannel>(_globalCfg, entry.cfg, sub, _domain, _metrics, idLabel, keySub, entry.av);
            if (_runtimeFlows)
            {
                entry.input->setRuntimeFlowsHandler(_runtimeFlows);
            }
            entry.input->start();
        }
        else
        {
            entry.output = std::make_unique<OutputChannel>(_globalCfg, entry.cfg, sub, _domain, _metrics, idLabel, entry.av, entry.audioMap);
            entry.output->start();
        }
    }

    void ChannelManager::stopEntry(Entry& entry)
    {
        if (entry.input)
        {
            entry.input->stop();
            entry.input.reset();
        }
        if (entry.output)
        {
            entry.output->stop();
            entry.output.reset();
        }
    }

    void ChannelManager::startAll()
    {
        std::lock_guard const lock{_mutex};
        for (auto& [idx, entry] : _entries)
        {
            if (!entry.input && !entry.output)
            {
                startEntry(entry);
            }
        }
        _started = true;
    }

    void ChannelManager::stopAll()
    {
        std::lock_guard const lock{_mutex};
        for (auto& [idx, entry] : _entries)
        {
            stopEntry(entry);
        }
        _started = false;
    }

    std::optional<std::string> ChannelManager::validateAgainstCard(config::ChannelConfig const& ch) const
    {
        if (static_cast<std::size_t>(ch.subdeviceIndex) >= _card.subDeviceCount())
        {
            return "channel " + std::to_string(ch.index) + ": sub-device index " + std::to_string(ch.subdeviceIndex) +
                   " does not exist on this card (" + std::to_string(_card.subDeviceCount()) + " sub-devices)";
        }
        auto const& sub = const_cast<dl::ICard&>(_card).subDevice(static_cast<std::size_t>(ch.subdeviceIndex));
        if (ch.direction == config::Direction::Input && !sub.info().supportsCapture)
        {
            return "channel " + std::to_string(ch.index) + ": sub-device does not support capture";
        }
        if (ch.direction == config::Direction::Output && !sub.info().supportsPlayback)
        {
            return "channel " + std::to_string(ch.index) + ": sub-device does not support playback";
        }
        if (ch.isFillKey())
        {
            auto const k = static_cast<std::size_t>(*ch.keySubdeviceIndex);
            if (k >= _card.subDeviceCount())
            {
                return "channel " + std::to_string(ch.index) + ": key sub-device index " + std::to_string(k) + " does not exist on this card (" +
                       std::to_string(_card.subDeviceCount()) + " sub-devices)";
            }
            if (!const_cast<dl::ICard&>(_card).subDevice(k).info().supportsCapture)
            {
                return "channel " + std::to_string(ch.index) + ": key sub-device does not support capture";
            }
        }
        if (ch.isAutoMode() && !sub.info().supportsInputFormatDetection)
        {
            return "channel " + std::to_string(ch.index) + ": CHx_VIDEO_MODE=auto requires input format detection support";
        }
        return std::nullopt;
    }

    std::variant<ChannelManager::ApplyResult, std::string> ChannelManager::applyChannels(std::vector<config::ChannelConfig> const& channels)
    {
        ApplyResult result;
        std::function<void(std::vector<config::ChannelConfig> const&)> listener;
        {
        std::lock_guard const lock{_mutex};

        for (auto const& ch : channels)
        {
            if (auto const err = validateAgainstCard(ch))
            {
                return *err;
            }
        }

        // Removed channels.
        for (auto it = _entries.begin(); it != _entries.end();)
        {
            bool present = false;
            for (auto const& ch : channels)
            {
                present = present || ch.index == it->first;
            }
            if (!present)
            {
                log::info("channel_removed", {{"channel_index", it->first}, {"channel_label", it->second.cfg.label}});
                stopEntry(it->second);
                result.removed.push_back(it->first);
                it = _entries.erase(it);
            }
            else
            {
                ++it;
            }
        }

        // Added / changed channels.
        for (auto const& ch : channels)
        {
            auto const it = _entries.find(ch.index);
            if (it == _entries.end())
            {
                auto& entry = _entries.emplace(ch.index, Entry{ch, nullptr, nullptr, makeAv(ch), std::make_shared<AudioMapControl>(config::effectiveAudioMap(ch))}).first->second;
                if (_started)
                {
                    startEntry(entry);
                }
                log::info("channel_added", {{"channel_index", ch.index}, {"channel_label", ch.label}});
                result.added.push_back(ch.index);
            }
            else if (!(it->second.cfg == ch) && it->second.cfg.sameExceptLive(ch))
            {
                // Only what applies live changed, no restart: the A/V delays
                // (§3.11), an output's channel map and its audio receivers'
                // routes (§3.4.1).
                auto& entry = it->second;
                if (entry.cfg.avVideoDelayMs != ch.avVideoDelayMs || entry.cfg.avAudioDelayMs != ch.avAudioDelayMs)
                {
                    entry.av->request(AvDelayMs{ch.avVideoDelayMs, ch.avAudioDelayMs});
                    log::info("channel_av_delay_changed",
                        {
                            {"channel_index", ch.index},
                            {"channel_label", ch.label},
                            {"video_delay_ms", ch.avVideoDelayMs},
                            {"audio_delay_ms", ch.avAudioDelayMs},
                        });
                }
                if (!(entry.cfg.audioFlows == ch.audioFlows) && entry.output)
                {
                    entry.output->updateAudioFlows(ch.audioFlows);
                }
                auto map = config::effectiveAudioMap(ch);
                if (map != config::effectiveAudioMap(entry.cfg))
                {
                    log::info("channel_audio_map_changed", {{"channel_index", ch.index}, {"channel_label", ch.label}});
                }
                entry.audioMap->set(std::move(map));
                entry.cfg = ch;
            }
            else if (!(it->second.cfg == ch))
            {
                if (it->second.cfg.avVideoDelayMs != ch.avVideoDelayMs || it->second.cfg.avAudioDelayMs != ch.avAudioDelayMs)
                {
                    it->second.av->request(AvDelayMs{ch.avVideoDelayMs, ch.avAudioDelayMs});
                }
                // §7.5.3: restart only the affected channel.
                log::info("channel_reconfigured", {{"channel_index", ch.index}, {"channel_label", ch.label}});
                stopEntry(it->second);
                it->second.cfg = ch;
                it->second.audioMap->set(config::effectiveAudioMap(ch));
                if (_started)
                {
                    startEntry(it->second);
                }
                result.restarted.push_back(ch.index);
            }
        }

        listener = _channelsChanged;
        }
        if (listener)
        {
            listener(channels);
        }
        return result;
    }

    std::vector<config::ChannelConfig> ChannelManager::channelConfigs() const
    {
        std::lock_guard const lock{_mutex};
        std::vector<config::ChannelConfig> out;
        out.reserve(_entries.size());
        for (auto const& [idx, entry] : _entries)
        {
            out.push_back(entry.cfg);
        }
        return out;
    }

    void ChannelManager::setRuntimeFlowsHandler(std::function<void(int, InputChannel::RuntimeFlows const&)> handler)
    {
        std::lock_guard const lock{_mutex};
        _runtimeFlows = std::move(handler);
    }

    void ChannelManager::setChannelsChangedHandler(std::function<void(std::vector<config::ChannelConfig> const&)> handler)
    {
        std::lock_guard const lock{_mutex};
        _channelsChanged = std::move(handler);
    }

    void ChannelManager::housekeeping()
    {
        std::lock_guard const lock{_mutex};
        for (auto& [idx, entry] : _entries)
        {
            if (entry.input)
            {
                entry.input->housekeeping();
            }
            if (entry.output)
            {
                entry.output->housekeeping();
            }
        }
    }

    std::vector<ChannelManager::ChannelView> ChannelManager::channels() const
    {
        std::lock_guard const lock{_mutex};
        std::vector<ChannelView> out;
        out.reserve(_entries.size());
        for (auto const& [idx, entry] : _entries)
        {
            ChannelView v;
            v.cfg = entry.cfg;
            Status const* status = nullptr;
            if (entry.input)
            {
                status = &entry.input->status();
                v.gpuCopy = entry.input->gpuCopy();
            }
            else if (entry.output)
            {
                status = &entry.output->status();
            }
            if (status != nullptr)
            {
                v.state = status->state.load();
                v.signalLocked = status->signalLocked.load();
                v.lastFrameTaiNs = status->lastFrameTaiNs.load();
                v.framesTotal = status->framesTotal.load();
                v.framesDropped = status->framesDropped.load();
                v.framesRepeated = status->framesRepeated.load();
                v.readOffsetGrains = status->readOffsetGrains.load();
                v.sdiOutput = status->sdiOutput();
                v.reconnects = status->reconnects.load();
                v.keySignalLocked = status->keySignalLocked.load();
                v.keyMissing = status->keyMissing.load();
                v.grainsCommitted = status->grainsCommitted.load();
                v.bufferedAudioFrames = status->bufferedAudioFrames.load();
                v.bufferedVideoFrames = status->bufferedVideoFrames.load();
                v.activeVideoFlowId = status->activeVideoFlowId();
                v.activeModeName = status->activeModeName();
            }
            out.push_back(std::move(v));
        }
        return out;
    }

    ChannelManager::Entry const* ChannelManager::findEntry(std::string const& id) const
    {
        for (auto const& [idx, entry] : _entries)
        {
            if (entry.cfg.label == id)
            {
                return &entry;
            }
        }
        if (!id.empty() && id.size() <= 3 && id.find_first_not_of("0123456789") == std::string::npos)
        {
            auto const it = _entries.find(std::stoi(id));
            if (it != _entries.end())
            {
                return &it->second;
            }
        }
        return nullptr;
    }

    std::vector<ChannelManager::AvView> ChannelManager::avViews() const
    {
        std::lock_guard const lock{_mutex};
        std::vector<AvView> out;
        out.reserve(_entries.size());
        for (auto const& [idx, entry] : _entries)
        {
            out.push_back(AvView{idx, entry.cfg.label, entry.cfg.direction, entry.av->view()});
        }
        return out;
    }

    std::optional<ChannelManager::AvView> ChannelManager::findAv(std::string const& id) const
    {
        std::lock_guard const lock{_mutex};
        auto const* entry = findEntry(id);
        if (entry == nullptr)
        {
            return std::nullopt;
        }
        return AvView{entry->cfg.index, entry->cfg.label, entry->cfg.direction, entry->av->view()};
    }

    std::variant<ChannelManager::AvView, ChannelManager::AvSetError> ChannelManager::setAvDelay(std::string const& id, AvDelayMs const& ms, int waitMs)
    {
        std::shared_ptr<AvDelayControl> av;
        AvView view;
        {
            std::lock_guard const lock{_mutex};
            auto* entry = const_cast<Entry*>(findEntry(id));
            if (entry == nullptr)
            {
                return AvSetError{404, "no channel " + id};
            }
            auto const fitted = fitAvDelay(ms, entry->av->capacity());
            if (auto const* err = std::get_if<std::string>(&fitted))
            {
                return AvSetError{422, *err};
            }
            entry->cfg.avVideoDelayMs = ms.videoMs;
            entry->cfg.avAudioDelayMs = ms.audioMs;
            entry->av->request(ms);
            av = entry->av;
            view = AvView{entry->cfg.index, entry->cfg.label, entry->cfg.direction, {}};
            log::info("av_delay_requested",
                {
                    {"channel_index", entry->cfg.index},
                    {"channel_label", entry->cfg.label},
                    {"video_delay_ms", ms.videoMs},
                    {"audio_delay_ms", ms.audioMs},
                });
        }
        // A running channel applies it with its next frame.
        auto const until = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
        view.av = av->view();
        while (view.av.state == "pending" && std::chrono::steady_clock::now() < until)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            view.av = av->view();
        }
        return view;
    }

    int ChannelManager::healthyCount() const
    {
        int n = 0;
        for (auto const& v : channels())
        {
            if (v.state == State::Healthy)
            {
                ++n;
            }
        }
        return n;
    }

    std::size_t ChannelManager::totalCount() const
    {
        std::lock_guard const lock{_mutex};
        return _entries.size();
    }
}
