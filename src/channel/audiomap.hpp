// SPDX-License-Identifier: MIT
// The channel map of an output (SPECIFICATION.md §3.4.1, IS-08): which audio
// receiver and channel each embedded DeckLink channel plays. Set by the
// channel manager, read by the output's audio callback at the next block;
// kept across restarts of the channel like the A/V delays.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include "config/config.hpp"

namespace mxldl::channel
{
    class AudioMapControl
    {
    public:
        explicit AudioMapControl(std::vector<config::AudioRoute> map)
            : _map(std::move(map))
        {
        }

        /// A new map: the output plays it from its next audio block.
        void set(std::vector<config::AudioRoute> map)
        {
            std::lock_guard const lock{_mutex};
            if (map == _map)
            {
                return;
            }
            _map = std::move(map);
            _generation.fetch_add(1, std::memory_order_release);
        }

        [[nodiscard]] std::vector<config::AudioRoute> get() const
        {
            std::lock_guard const lock{_mutex};
            return _map;
        }

        /// Changes with every set() that changed the map.
        [[nodiscard]] std::uint64_t generation() const
        {
            return _generation.load(std::memory_order_acquire);
        }

    private:
        mutable std::mutex _mutex;
        std::vector<config::AudioRoute> _map;
        std::atomic<std::uint64_t> _generation{1};
    };
}
