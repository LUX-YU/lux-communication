#include <lux/communication/DiscoveryBinding.hpp>

#include <utility>

#include <lux/communication/Domain.hpp>
#include <lux/communication/NodeImpl.hpp>
#include <lux/communication/detail/Hash.hpp>
#include <lux/communication/Report.hpp>
#include <lux/communication/discovery/DiscoveryPacket.hpp>
#include <lux/communication/discovery/ShmRegistryDefs.hpp>

namespace lux::communication::detail
{
    using discovery::DiscoveryEventType;
    using discovery::Role;

    DiscoveryBinding::DiscoveryBinding(Node &node, Role role, std::string topic, const detail::MessageType &type,
                                       std::vector<codec::Codec> codecs, Reach reach)
        : node_(node), node_name_(node.name()), role_(role), topic_name_(std::move(topic)), type_name_(type.name),
          type_hash_(type.hash),
          topic_hash_(detail::fnv1a_64(topic_name_)), domain_id_(node.domain().id()), reach_(reach),
          codecs_(std::move(codecs)), encodings_(announcedEncodings(codecs_))
    {
    }

    DiscoveryBinding::~DiscoveryBinding() = default; // unbind() has been called: the hooks are gone with the derived class

    void DiscoveryBinding::bind(uint16_t net_port)
    {
        auto &ds = *detail::implOf(node_).discovery(); // non-null whenever the node reaches beyond the process

        // A name the announcements cannot hold whole would be cut, and the
        // cut name matches nothing on the other side (names are compared
        // whole): not announced at all, and said so.
        static_assert(sizeof(discovery::DiscoveryPacket::topic_name) == discovery::kMaxTopicNameLen);
        if (topic_name_.size() >= discovery::kMaxTopicNameLen)
        {
            report(DiagnosticCode::TopicNameTooLong, about(),
                   std::to_string(topic_name_.size()) + " characters; at most " +
                       std::to_string(discovery::kMaxTopicNameLen - 1));
            return;
        }

        self_id_ = ds.announce({.topic_name = topic_name_,
                                .type_name = type_name_,
                                .type_hash = type_hash_,
                                .role = role_,
                                .encodings = encodings_,
                                .node = node_.index(),
                                .networked = reach_ >= Reach::Network,
                                .net_port = net_port});

        listener_id_ = ds.addListener(topic_name_, [this](const discovery::DiscoveryEvent &ev) { onEvent(ev); });

        const Role peers = role_ == Role::Publisher ? Role::Subscriber : Role::Publisher;
        for (const auto &peer : ds.lookup(topic_name_, peers))
            found(peer, /*first_time=*/true);
    }

    void DiscoveryBinding::unbind()
    {
        if (!listener_id_)
            return;
        auto &ds = *detail::implOf(node_).discovery();
        ds.removeListener(listener_id_); // returns once our callback is not running
        ds.withdraw(self_id_);
        listener_id_ = 0;
    }

    LocalSide DiscoveryBinding::here() const
    {
        return {detail::implOf(node_).discovery()->machine(), reach_, node_.options().network};
    }

    About DiscoveryBinding::about() const
    {
        return {node_name_, topic_name_};
    }

    void DiscoveryBinding::onEvent(const discovery::DiscoveryEvent &ev)
    {
        if (ev.endpoint.role == role_)
            return; // one of ours: not a peer
        switch (ev.type)
        {
        case DiscoveryEventType::EndpointDiscovered:
            found(ev.endpoint, /*first_time=*/true);
            break;
        case DiscoveryEventType::EndpointUpdated:
            // It has something new for someone (a publisher's ring for a
            // subscriber, say): try again what may not have worked before.
            found(ev.endpoint, /*first_time=*/false);
            break;
        case DiscoveryEventType::EndpointLost:
            lost(ev.endpoint);
            break;
        }
    }

    void DiscoveryBinding::found(const discovery::TopicEndpoint &peer, bool first_time)
    {
        // Why a peer is not connected is said when it appears, not again on
        // each of its updates.
        const detail::About who = about();
        const detail::About* report = first_time ? &who : nullptr;
        if (!acceptPeerType(type_hash_, type_name_, peer, report))
            return;

        // Same-process peers are on the topic's own list, and never come
        // through here; what is out of reach stays unconnected.
        const auto kind = selectTransport(peer, here());
        if (!kind || *kind == ChannelKind::Intra)
            return;

        // The message is the same; is there a way of writing it that both
        // of us know?  The peer asks itself the same about us and comes to
        // the same answer.
        const codec::EncodingId encoding = agreeEncoding(encodings_, peer, *kind, report);
        if (!encoding)
            return;

        if (*kind == ChannelKind::Shm)
            shmPeerFound(peer, encoding);
        else
            netPeerFound(peer, encoding, netAddressOf(peer, here()));
    }

    void DiscoveryBinding::lost(const discovery::TopicEndpoint &peer)
    {
        if (peer.type_hash != type_hash_)
            return; // never connected
        const auto kind = selectTransport(peer, here());
        if (!kind || *kind == ChannelKind::Intra)
            return;
        if (*kind == ChannelKind::Shm)
            shmPeerLost(peer);
        else
            netPeerLost(peer);
    }

} // namespace lux::communication::detail
