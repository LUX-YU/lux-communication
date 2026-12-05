#include <lux/communication/PeerMatching.hpp>

#include <algorithm>

namespace lux::communication::detail
{
    std::vector<codec::Codec> offeredCodecs(About about, std::vector<codec::Codec> available,
                                            const std::vector<codec::Format>& wanted)
    {
        std::vector<codec::Codec> offered;
        if (wanted.empty())
        {
            offered = std::move(available);
        }
        else
        {
            for (const codec::Format format : wanted)
            {
                const auto it = std::find_if(available.begin(), available.end(),
                                             [&](const codec::Codec& c) { return c.id.format() == format; });
                if (it == available.end())
                {
                    // A type's own bytes are there or not; the others come with a format.
                    const bool own = codec::isOwnBytes(format);
                    report(DiagnosticCode::EncodingUnavailable, about,
                           codec::formatName(format) + (own ? ": the message type does not have it"
                                                            : ": register the format before creating the endpoint"));
                    continue;
                }
                const bool listed = std::any_of(offered.begin(), offered.end(),
                                                [&](const codec::Codec& c) { return c.id == it->id; });
                if (!listed)
                    offered.push_back(*it);
            }
        }

        if (offered.size() > codec::kMaxEncodings)
        {
            report(DiagnosticCode::TooManyEncodings, about,
                   std::to_string(offered.size()) + " for " + std::to_string(codec::kMaxEncodings) + " places");
            offered.resize(codec::kMaxEncodings);
        }
        return offered;
    }

    std::array<uint64_t, codec::kMaxEncodings> announcedEncodings(std::span<const codec::Codec> codecs)
    {
        std::array<uint64_t, codec::kMaxEncodings> ids{};
        for (size_t i = 0; i < codecs.size() && i < ids.size(); ++i)
            ids[i] = codecs[i].id.value();
        return ids;
    }
}

namespace lux::communication
{
    std::string describePeer(const discovery::TopicEndpoint& peer)
    {
        std::string s = peer.role == discovery::Role::Publisher ? "the publisher" : "the subscriber";
        s += " in process " + std::to_string(peer.id.process.pid);
        if (!peer.hostname.empty())
            s += " on " + peer.hostname;
        return s;
    }

    codec::EncodingId agreeEncoding(std::span<const uint64_t> mine, const discovery::TopicEndpoint& peer,
                                    ChannelKind kind, const detail::About* report)
    {
        const bool peer_publishes = peer.role == discovery::Role::Publisher;
        const std::span<const uint64_t> theirs(peer.encodings);
        const codec::EncodingId chosen = codec::choose(peer_publishes ? theirs : mine,
                                                       peer_publishes ? mine : theirs,
                                                       /*same_machine=*/kind == ChannelKind::Shm);
        if (!chosen && report)
        {
            detail::report(DiagnosticCode::NoCommonEncoding, *report,
                           describePeer(peer) + "; ours: " + codec::describe(mine) + "; theirs: " +
                               codec::describe(theirs));
        }
        return chosen;
    }
}
