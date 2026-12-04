// SPDX-License-Identifier: MIT
// NMOS-style MXL flow-descriptor JSON builders (MXL v1.0 flow definition
// format, cf. dmf-mxl/mxl examples/flow-configs).
#pragma once

#include <string>

#include "config/config.hpp"
#include "config/videomodes.hpp"
#include "util/uuid.hpp"

namespace mxldl::mxlbridge
{
    struct VideoFlowParams
    {
        util::Uuid id{};
        std::string label;
        std::string description;
        std::string groupHint; // urn:x-nmos:tag:grouphint/v1.0 value
        std::optional<util::Uuid> sourceId;
        std::optional<util::Uuid> deviceId;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::int64_t rateNumerator = 0;
        std::int64_t rateDenominator = 1;
        bool interlaced = false;
        bool bottomFieldFirst = false; // interlaced_bff instead of interlaced_tff
        bool withAlpha = false; // video/v210a
        /// v210a whose fill is premultiplied by its alpha: the flow gets the
        /// tag urn:x-livemotion:alpha = ["premultiplied"]. Without the tag a
        /// v210a flow is straight (MXL).
        bool premultipliedAlpha = false;
    };

    struct AudioFlowParams
    {
        util::Uuid id{};
        std::string label;
        std::string description;
        std::string groupHint;
        std::optional<util::Uuid> sourceId;
        std::optional<util::Uuid> deviceId;
        std::uint32_t channelCount = 0; // 48 kHz float32 fixed by MXL v1.0
    };

    struct AncFlowParams
    {
        util::Uuid id{};
        std::string label;
        std::string description;
        std::string groupHint;
        std::optional<util::Uuid> sourceId;
        std::optional<util::Uuid> deviceId;
        // Grain rate: the video's frame rate, or twice it (the field rate)
        // for an interlaced video (one grain per field).
        std::int64_t rateNumerator = 0;
        std::int64_t rateDenominator = 1;
    };

    /// The tag that marks a v210a flow with premultiplied fill (§3.3).
    inline constexpr char const* kAlphaTag = "urn:x-livemotion:alpha";
    inline constexpr char const* kAlphaPremultiplied = "premultiplied";

    std::string buildVideoFlowDef(VideoFlowParams const& p);
    std::string buildAudioFlowDef(AudioFlowParams const& p);
    std::string buildAncFlowDef(AncFlowParams const& p);

    /// Writer options JSON carrying maxCommitBatchSizeHint (§4.2
    /// CHx_COMMIT_BATCH_HINT → mxlCreateFlowWriter options).
    std::string buildWriterOptions(int commitBatchHint);
}
