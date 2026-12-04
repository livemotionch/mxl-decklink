// SPDX-License-Identifier: MIT
#include "fillkey_pairer.hpp"

#include <cstring>

#include "util/fillkey.hpp"

namespace mxldl::channel
{
    FillKeyPairer::FillKeyPairer(Compose compose)
        : _compose(std::move(compose))
    {}

    void FillKeyPairer::setFramePeriodNs(std::uint64_t periodNs)
    {
        std::lock_guard const lock{_mutex};
        _halfPeriodNs = static_cast<std::int64_t>(periodNs / 2);
    }

    void FillKeyPairer::setMatchOnHardware(bool on)
    {
        std::lock_guard const lock{_mutex};
        _matchOnHardware = on;
    }

    std::int64_t FillKeyPairer::diffNs(FrameStamp const& a, FrameStamp const& b) const
    {
        if (_matchOnHardware && a.hasHardware && b.hasHardware)
        {
            return static_cast<std::int64_t>(a.hardwareNs - b.hardwareNs);
        }
        return static_cast<std::int64_t>(a.arrivalNs - b.arrivalNs);
    }

    bool FillKeyPairer::matches(FrameStamp const& a, FrameStamp const& b) const
    {
        auto const d = diffNs(a, b);
        return d <= _halfPeriodNs && d >= -_halfPeriodNs;
    }

    int FillKeyPairer::pendingKeyFor(FrameStamp const& fill)
    {
        int found = kNone;
        for (std::size_t i = 0; i < _keys.size(); ++i)
        {
            auto& k = _keys[i];
            if (k.state != SlotState::Pending)
            {
                continue;
            }
            if (matches(k.key.stamp, fill))
            {
                found = static_cast<int>(i);
            }
            else if (diffNs(k.key.stamp, fill) < 0)
            {
                // Older than this fill: its fill is gone (fills only move on).
                k.state = SlotState::Free;
            }
        }
        return found;
    }

    int FillKeyPairer::takeFreeFill()
    {
        for (std::size_t i = 0; i < _fills.size(); ++i)
        {
            if (_fills[i].state == SlotState::Free)
            {
                _fills[i].state = SlotState::Writing;
                return static_cast<int>(i);
            }
        }
        return kNone;
    }

    void FillKeyPairer::pushJob(Job job)
    {
        if (_queueSize == _queue.size())
        {
            // Cannot happen with the slot counts (every job holds a slot).
            _dropped.fetch_add(1);
            if (job.fill != kNone)
            {
                _fills[static_cast<std::size_t>(job.fill)].state = SlotState::Free;
            }
            if (job.key != kNone)
            {
                _keys[static_cast<std::size_t>(job.key)].state = SlotState::Free;
            }
            return;
        }
        _queue[(_queueHead + _queueSize) % _queue.size()] = job;
        ++_queueSize;
    }

    bool FillKeyPairer::claimComposer()
    {
        if (_composing)
        {
            return false;
        }
        _composing = true;
        return true;
    }

    void FillKeyPairer::execute(Job const& job, Fill const* direct)
    {
        Fill const* fill = direct;
        if (job.fill != kNone)
        {
            fill = &_fills[static_cast<std::size_t>(job.fill)].meta;
        }
        Key const* key = job.key != kNone ? &_keys[static_cast<std::size_t>(job.key)].key : nullptr;
        (key != nullptr ? _paired : _missing).fetch_add(1);
        if (_compose && fill != nullptr)
        {
            _compose(*fill, key);
        }
    }

    void FillKeyPairer::releaseLocked(Job const& job)
    {
        if (job.fill != kNone)
        {
            _fills[static_cast<std::size_t>(job.fill)].state = SlotState::Free;
        }
        if (job.key != kNone)
        {
            _keys[static_cast<std::size_t>(job.key)].state = SlotState::Free;
        }
    }

    void FillKeyPairer::drain(bool release)
    {
        std::unique_lock lock{_mutex};
        while (_queueSize > 0)
        {
            Job const job = _queue[_queueHead];
            _queueHead = (_queueHead + 1) % _queue.size();
            --_queueSize;
            lock.unlock();
            execute(job, nullptr);
            lock.lock();
            releaseLocked(job);
        }
        if (release)
        {
            _composing = false;
        }
    }

    void FillKeyPairer::stash(Fill const& fill, int key)
    {
        int slot = kNone;
        {
            std::lock_guard const lock{_mutex};
            slot = takeFreeFill();
            if (slot == kNone)
            {
                _dropped.fetch_add(1);
                if (key != kNone)
                {
                    _keys[static_cast<std::size_t>(key)].state = SlotState::Free;
                }
                return;
            }
        }

        auto& s = _fills[static_cast<std::size_t>(slot)];
        std::size_t const bytes = fill.rowBytes * fill.height;
        s.bytes.resize(bytes);
        std::memcpy(s.bytes.data(), fill.bytes, bytes);
        s.meta = fill;
        s.meta.bytes = s.bytes.data();

        bool compose = false;
        {
            std::lock_guard const lock{_mutex};
            if (key == kNone)
            {
                // The key may have come while the fill was copied.
                key = pendingKeyFor(fill.stamp);
                if (key != kNone)
                {
                    _keys[static_cast<std::size_t>(key)].state = SlotState::Queued;
                }
            }
            if (key != kNone)
            {
                s.state = SlotState::Queued;
                pushJob({slot, key});
                compose = claimComposer();
            }
            else
            {
                s.state = SlotState::Pending;
            }
        }
        if (compose)
        {
            drain();
        }
    }

    void FillKeyPairer::onFill(Fill const& fill)
    {
        int key = kNone;
        bool composer = false;
        {
            std::lock_guard const lock{_mutex};
            // A fill still waiting has had one frame period for its key.
            for (std::size_t i = 0; i < _fills.size(); ++i)
            {
                if (_fills[i].state == SlotState::Pending)
                {
                    _fills[i].state = SlotState::Queued;
                    pushJob({static_cast<int>(i), kNone});
                }
            }
            key = pendingKeyFor(fill.stamp);
            if (key != kNone)
            {
                _keys[static_cast<std::size_t>(key)].state = SlotState::Queued;
            }
            if (key != kNone || _queueSize > 0)
            {
                composer = claimComposer();
            }
        }

        if (composer)
        {
            drain(key == kNone); // older fills first
            if (key != kNone)
            {
                // The key is here and nobody else composes: straight from
                // the capture's frame, no copy.
                Job const job{kNone, key};
                execute(job, &fill);
                {
                    std::lock_guard const lock{_mutex};
                    releaseLocked(job);
                }
                drain();
                return;
            }
        }
        // The key is not here yet, or the other thread composes: keep a copy.
        stash(fill, key);
    }

    void FillKeyPairer::flushPendingFill()
    {
        bool composer = false;
        {
            std::lock_guard const lock{_mutex};
            for (std::size_t i = 0; i < _fills.size(); ++i)
            {
                if (_fills[i].state == SlotState::Pending)
                {
                    _fills[i].state = SlotState::Queued;
                    pushJob({static_cast<int>(i), kNone});
                }
            }
            if (_queueSize > 0)
            {
                composer = claimComposer();
            }
        }
        if (composer)
        {
            drain();
        }
    }

    void FillKeyPairer::onKey(std::uint8_t const* v210, std::size_t rowBytes, std::uint32_t width, std::uint32_t height,
        FrameStamp const& stamp, bool hasSignal)
    {
        int slot = kNone;
        {
            std::lock_guard const lock{_mutex};
            for (std::size_t i = 0; i < _keys.size(); ++i)
            {
                if (_keys[i].state == SlotState::Free)
                {
                    slot = static_cast<int>(i);
                    break;
                }
            }
            if (slot == kNone)
            {
                // Keys without fills (fill without signal): reuse the oldest.
                for (std::size_t i = 0; i < _keys.size(); ++i)
                {
                    if (_keys[i].state == SlotState::Pending &&
                        (slot == kNone || _keys[i].seq < _keys[static_cast<std::size_t>(slot)].seq))
                    {
                        slot = static_cast<int>(i);
                    }
                }
            }
            if (slot == kNone)
            {
                _dropped.fetch_add(1);
                return;
            }
            _keys[static_cast<std::size_t>(slot)].state = SlotState::Writing;
            _keys[static_cast<std::size_t>(slot)].seq = ++_keySeq;
        }

        auto& k = _keys[static_cast<std::size_t>(slot)].key;
        k.stamp = stamp;
        k.width = width;
        k.height = height;
        k.valid = hasSignal && v210 != nullptr;
        if (k.valid)
        {
            k.stride = util::keyStride(width);
            k.samples.resize(k.stride * height);
            for (std::uint32_t y = 0; y < height; ++y)
            {
                util::v210LumaToKey(v210 + static_cast<std::size_t>(y) * rowBytes, width, k.samples.data() + static_cast<std::size_t>(y) * k.stride);
            }
        }

        bool composer = false;
        {
            std::lock_guard const lock{_mutex};
            auto& ks = _keys[static_cast<std::size_t>(slot)];
            ks.state = SlotState::Pending;
            for (std::size_t i = 0; i < _fills.size(); ++i)
            {
                auto& f = _fills[i];
                if (f.state != SlotState::Pending)
                {
                    continue;
                }
                if (matches(k.stamp, f.meta.stamp))
                {
                    f.state = SlotState::Queued;
                    ks.state = SlotState::Queued;
                    pushJob({static_cast<int>(i), slot});
                }
                else if (diffNs(k.stamp, f.meta.stamp) > 0)
                {
                    // Keys come in order: this fill's key has passed.
                    f.state = SlotState::Queued;
                    pushJob({static_cast<int>(i), kNone});
                }
                else if (ks.state == SlotState::Pending)
                {
                    // This key is older than the waiting fill: its fill has gone.
                    ks.state = SlotState::Free;
                }
            }
            if (_queueSize > 0)
            {
                composer = claimComposer();
            }
        }
        if (composer)
        {
            drain();
        }
    }

    void FillKeyPairer::reset()
    {
        std::lock_guard const lock{_mutex};
        for (auto& f : _fills)
        {
            f.state = SlotState::Free;
        }
        for (auto& k : _keys)
        {
            k.state = SlotState::Free;
        }
        _queueHead = 0;
        _queueSize = 0;
        _composing = false;
    }

    FillKeyPairer::Stats FillKeyPairer::stats() const
    {
        return {_paired.load(), _missing.load(), _dropped.load()};
    }
}
