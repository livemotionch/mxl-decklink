// SPDX-License-Identifier: MIT
#include "nmos/routing.hpp"

#include <filesystem>

#include "util/uuid.hpp"

namespace mxldl::nmosroute
{
    namespace
    {
        util::Uuid cardSeed(std::uint32_t cardPersistentId)
        {
            util::Uuid seed{};
            seed.bytes[0] = static_cast<std::uint8_t>(cardPersistentId >> 24);
            seed.bytes[1] = static_cast<std::uint8_t>(cardPersistentId >> 16);
            seed.bytes[2] = static_cast<std::uint8_t>(cardPersistentId >> 8);
            seed.bytes[3] = static_cast<std::uint8_t>(cardPersistentId);
            seed.bytes[6] = 0x40;
            seed.bytes[8] = 0x80;
            return seed;
        }

        std::string idFor(util::Uuid const& seed, std::string const& name)
        {
            return util::deriveUuid(seed, name).toString();
        }

        std::string idNamed(config::Config const& cfg, std::uint32_t cardPersistentId, std::string const& name)
        {
            if (!cfg.nmosSeed.empty())
            {
                return idFromSeed(cfg.nmosSeed, name);
            }
            return idFor(cardSeed(cardPersistentId), name);
        }

        config::ChannelConfig* findChannel(std::vector<config::ChannelConfig>& channels, int index)
        {
            for (auto& ch : channels)
            {
                if (ch.index == index)
                {
                    return &ch;
                }
            }
            return nullptr;
        }

        DomainBinding const* findDomain(std::vector<DomainBinding> const& domains, std::string const& id)
        {
            for (auto const& d : domains)
            {
                if (d.id == id)
                {
                    return &d;
                }
            }
            return nullptr;
        }
    }

    std::string stableId(std::uint32_t cardPersistentId, std::string const& name)
    {
        return idFor(cardSeed(cardPersistentId), name);
    }

    std::string idFromSeed(std::string const& seed, std::string const& name)
    {
        return util::uuidV5(util::uuidNamespaceDns(), "mxl-decklink/" + seed + "/" + name).toString();
    }

    std::string nodeIdForCard(std::uint32_t cardPersistentId)
    {
        return stableId(cardPersistentId, "node");
    }

    std::string nodeIdFor(config::Config const& cfg, std::uint32_t cardPersistentId)
    {
        return idNamed(cfg, cardPersistentId, "node");
    }

    std::vector<Leg> enumerateLegs(config::Config const& cfg, std::uint32_t cardPersistentId)
    {
        std::vector<Leg> legs;
        for (auto const& ch : cfg.channels)
        {
            bool const sender = ch.direction == config::Direction::Input;
            auto const role = sender ? std::string("sender") : std::string("receiver");
            auto const prefix = "ch" + std::to_string(ch.index) + "/";

            Leg video;
            video.id = idNamed(cfg, cardPersistentId, role + "/" + prefix + "video");
            video.channelIndex = ch.index;
            video.kind = LegKind::Video;
            video.sender = sender;
            video.sourceId = idNamed(cfg, cardPersistentId, "source/" + prefix + "video");
            video.initialFlowId = ch.videoFlowId.toString();
            legs.push_back(std::move(video));

            if (ch.audioEnable)
            {
                for (auto const& af : ch.audioFlows)
                {
                    auto const key = prefix + "audio" + std::to_string(af.index);
                    Leg audio;
                    audio.id = idNamed(cfg, cardPersistentId, role + "/" + key);
                    audio.channelIndex = ch.index;
                    audio.kind = LegKind::Audio;
                    audio.audioIndex = af.index;
                    audio.sender = sender;
                    audio.sourceId = idNamed(cfg, cardPersistentId, "source/" + key);
                    audio.initialFlowId = af.flowId.toString();
                    legs.push_back(std::move(audio));
                }
            }

            if (ch.ancEnable && ch.ancFlowId)
            {
                Leg anc;
                anc.id = idNamed(cfg, cardPersistentId, role + "/" + prefix + "anc");
                anc.channelIndex = ch.index;
                anc.kind = LegKind::Anc;
                anc.sender = sender;
                anc.sourceId = idNamed(cfg, cardPersistentId, "source/" + prefix + "anc");
                anc.initialFlowId = ch.ancFlowId->toString();
                legs.push_back(std::move(anc));
            }
        }
        return legs;
    }

    std::string channelMapInputId(int channelIndex, int audioIndex)
    {
        return "ch" + std::to_string(channelIndex) + "-audio-" + std::to_string(audioIndex + 1);
    }

    std::string channelMapOutputId(int channelIndex)
    {
        return "ch" + std::to_string(channelIndex);
    }

    std::optional<std::pair<int, int>> parseChannelMapInputId(std::string const& id)
    {
        auto const parseNumber = [](std::string const& text) -> std::optional<int> {
            if (text.empty() || text.size() > 4 || text.find_first_not_of("0123456789") != std::string::npos)
            {
                return std::nullopt;
            }
            return std::stoi(text);
        };
        auto const sep = id.find("-audio-");
        if (id.rfind("ch", 0) != 0 || sep == std::string::npos)
        {
            return std::nullopt;
        }
        auto const channel = parseNumber(id.substr(2, sep - 2));
        auto const receiver = parseNumber(id.substr(sep + 7));
        if (!channel || !receiver || *receiver < 1)
        {
            return std::nullopt;
        }
        return std::make_pair(*channel, *receiver - 1);
    }

    ChannelMap channelMapOf(config::ChannelConfig const& ch)
    {
        ChannelMap out;
        for (auto const& route : config::effectiveAudioMap(ch))
        {
            if (route.routed())
            {
                out.push_back(ChannelMapEntry{channelMapInputId(ch.index, route.flow), route.channel});
            }
            else
            {
                out.push_back(std::nullopt);
            }
        }
        return out;
    }

    std::optional<std::string> applyChannelMap(config::ChannelConfig& ch, ChannelMap const& map)
    {
        if (ch.direction != config::Direction::Output || !ch.audioEnable)
        {
            return "channel " + std::to_string(ch.index) + " is no output with audio";
        }
        if (map.size() != static_cast<std::size_t>(ch.audioChannelCount))
        {
            return "the map has " + std::to_string(map.size()) + " channels, the output " + std::to_string(ch.audioChannelCount);
        }
        std::vector<config::AudioRoute> routes(map.size());
        for (std::size_t k = 0; k < map.size(); ++k)
        {
            if (!map[k])
            {
                continue;
            }
            auto const parsed = parseChannelMapInputId(map[k]->input);
            if (!parsed || parsed->first != ch.index || map[k]->channelIndex < 0 || map[k]->channelIndex >= config::kOutputAudioInputChannels)
            {
                continue; // not an input of this output: silence
            }
            routes[k] = config::AudioRoute{parsed->second, map[k]->channelIndex};
        }
        ch.audioMap = std::move(routes);
        return std::nullopt;
    }

    std::optional<std::string> applyActivation(std::vector<config::ChannelConfig>& channels, std::vector<Leg> const& legs, Activation const& activation,
        std::vector<DomainBinding> const& domains, std::string const& primaryDomainPath, bool requireDomainDirectory)
    {
        Leg const* leg = nullptr;
        for (auto const& candidate : legs)
        {
            if (candidate.id == activation.legId)
            {
                leg = &candidate;
                break;
            }
        }
        if (leg == nullptr)
        {
            return "no NMOS sender/receiver with id " + activation.legId;
        }

        auto* channel = findChannel(channels, leg->channelIndex);
        if (channel == nullptr)
        {
            return "channel " + std::to_string(leg->channelIndex) + " is no longer configured";
        }

        auto const* domain = findDomain(domains, activation.domainId);
        if (activation.masterEnable && domain == nullptr)
        {
            return "mxl_domain_id " + activation.domainId + " is not a domain mounted in this process";
        }
        if (leg->sender && domain != nullptr && domain->path != primaryDomainPath)
        {
            return "MXL senders write only the configured domain " + primaryDomainPath;
        }

        util::Uuid flowId{};
        bool haveFlow = false;
        if (activation.flowId)
        {
            auto const parsed = util::parseUuid(*activation.flowId);
            if (!parsed)
            {
                return "mxl_flow_id is not a UUID";
            }
            flowId = *parsed;
            haveFlow = true;
        }
        if (activation.masterEnable && (!haveFlow || flowId.isNil()))
        {
            return "master_enable requires a non-nil mxl_flow_id";
        }

        auto updated = *channel;
        if (leg->kind == LegKind::Video)
        {
            updated.videoMxlActive = activation.masterEnable;
            if (haveFlow)
            {
                updated.videoFlowId = flowId;
            }
        }
        else if (leg->kind == LegKind::Audio)
        {
            bool found = false;
            for (auto& af : updated.audioFlows)
            {
                if (af.index == leg->audioIndex)
                {
                    af.mxlActive = activation.masterEnable;
                    if (haveFlow)
                    {
                        af.flowId = flowId;
                    }
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                return "audio flow " + std::to_string(leg->audioIndex) + " is not configured on channel " + std::to_string(leg->channelIndex);
            }
        }
        else
        {
            updated.ancMxlActive = activation.masterEnable;
            if (haveFlow)
            {
                updated.ancFlowId = flowId;
            }
        }

        if (!leg->sender && leg->kind != LegKind::Anc)
        {
            // Each receiver keeps its own domain: the video and the audio of
            // one output may come from different functions (domains).
            std::string path;
            if (domain != nullptr && domain->path != primaryDomainPath)
            {
                path = domain->path;
            }
            if (leg->kind == LegKind::Video)
            {
                updated.readerDomainPath = path;
            }
            else
            {
                for (auto& af : updated.audioFlows)
                {
                    if (af.index == leg->audioIndex)
                    {
                        af.readerDomainPath = path;
                    }
                }
            }
            if (domain != nullptr && requireDomainDirectory && !std::filesystem::is_directory(domain->path))
            {
                return "MXL domain directory does not exist: " + domain->path;
            }
        }

        *channel = std::move(updated);
        return std::nullopt;
    }
}
