#pragma once
/// DiscoveryBinding — what a publisher and a subscriber do alike to find the
/// peers they connect to outside the process.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <lux/communication/PeerMatching.hpp>
#include <lux/communication/Reach.hpp>
#include <lux/communication/TypeIdentity.hpp>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/discovery/DiscoveryService.hpp>
#include <lux/communication/platform/Ipv4.hpp>

namespace lux::communication
{
    class Node;
}

namespace lux::communication::detail
{
    /// The part of an endpoint's way out of the process that has to do with
    /// discovery.  It announces the endpoint, hears of the peers on its topic
    /// (the other role), and sorts out the ones it does not connect: another
    /// message type, out of reach, no encoding in common.  The rest it hands
    /// to the hooks, told apart by the transport they are reached over; the
    /// publisher's and the subscriber's Remote connect them, each its own way.
    ///
    /// The hooks run on a discovery thread, or on the caller's during bind().
    /// A peer may be reported found again (it announced a change): connecting
    /// it is up to the hook, once.  A derived class calls unbind() before it
    /// goes; after that no hook runs.
    class DiscoveryBinding
    {
    public:
        DiscoveryBinding(const DiscoveryBinding &) = delete;
        DiscoveryBinding &operator=(const DiscoveryBinding &) = delete;

    protected:
        /// @p role: ours.  @p codecs: what the endpoint has of its message,
        /// in its order of preference (at most codec::kMaxEncodings).
        DiscoveryBinding(Node &node, discovery::Role role, std::string topic, const detail::MessageType &type,
                         std::vector<codec::Codec> codecs, Reach reach);
        ~DiscoveryBinding();

        /// Announce the endpoint — its network transport on @p net_port, 0
        /// for none — and hear of its peers from now on: those known already
        /// at once, the others as they come and go.
        void bind(uint16_t net_port);

        /// Hear of no more peers and withdraw the announcement.  On return no
        /// hook is running, and none will.
        void unbind();

        // ── Hooks ──

        /// A peer on this machine, reached through shared memory, that
        /// settled on @p encoding with us.
        virtual void shmPeerFound(const discovery::TopicEndpoint &peer, codec::EncodingId encoding) = 0;
        /// A peer reached over the network that settled on @p encoding
        /// with us; at @p at, when it announced a port (a publisher's TCP
        /// listener, a subscriber's datagram socket).  A subscriber without
        /// one is reached over TCP alone — by what the publisher sends that
        /// way: large messages, and all of a Reliable publisher's — a
        /// publisher without one by its datagrams alone.
        virtual void netPeerFound(const discovery::TopicEndpoint &peer, codec::EncodingId encoding,
                                  std::optional<platform::Ipv4Endpoint> at) = 0;
        /// A peer reported found before has gone (withdrawn, or timed out).
        /// Also for peers that were found and not connected.
        virtual void shmPeerLost(const discovery::TopicEndpoint &peer) = 0;
        virtual void netPeerLost(const discovery::TopicEndpoint &peer) = 0;

        // ── What the endpoint is ──

        Node &node_;
        /// The node's name, our own copy: reports name it after the node may
        /// have gone (a publisher's send() that comes too late, see
        /// PublisherBase::Remote::disconnect()).
        const std::string node_name_;
        const discovery::Role role_;
        const std::string topic_name_;
        const std::string type_name_;
        const uint64_t type_hash_; ///< what both ends must agree on before they connect
        const uint64_t topic_hash_;
        const size_t domain_id_;
        const Reach reach_; ///< the smaller of the node's and the endpoint's

        /// The encodings the endpoint has, in its order of preference, and
        /// their ids as announced.
        const std::vector<codec::Codec> codecs_;
        const std::array<uint64_t, codec::kMaxEncodings> encodings_;

        /// Whom reports about this endpoint name: its node and topic.
        About about() const;

        /// Who we are to our peers (TopicEndpoint::id), once bound.
        discovery::EndpointId self_id_{};

    private:
        /// Where this endpoint stands, for choosing transports to its peers.
        LocalSide here() const;

        void onEvent(const discovery::DiscoveryEvent &ev);
        /// @p first_time: report why it is not connected, if it is not.
        void found(const discovery::TopicEndpoint &peer, bool first_time);
        void lost(const discovery::TopicEndpoint &peer);

        uint64_t listener_id_ = 0;
    };

} // namespace lux::communication::detail
