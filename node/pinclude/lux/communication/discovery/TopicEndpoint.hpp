#pragma once
#include <array>
#include <cstdint>
#include <string>

#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/discovery/EndpointId.hpp>
#include <lux/communication/platform/Ipv4.hpp>

namespace lux::communication::discovery
{
    /// Which side of a topic an endpoint is on.
    /// The numeric values are the on-wire / in-SHM encoding.
    enum class Role : uint8_t
    {
        Publisher = 1,
        Subscriber = 2,
    };

    /// One publisher or subscriber of a topic, as seen by discovery.
    ///
    /// This is the only endpoint record in the library: the SHM registry, the
    /// multicast packets and the public API all convert to / from it.
    struct TopicEndpoint
    {
        // ── What it is (filled by the caller of DiscoveryService::announce) ──
        std::string topic_name;
        std::string type_name;
        uint64_t type_hash = 0;
        Role role = Role::Publisher;

        /// The encodings the endpoint has for the message (codec::EncodingId
        /// values, in its order of preference; 0 = unused).  Two endpoints
        /// connect when they share one: see codec::choose.
        std::array<uint64_t, codec::kMaxEncodings> encodings{};

        // ── Who it is and where it lives (filled by DiscoveryService) ──
        uint64_t domain_id = 0;
        EndpointId id;
        /// The machine's name, for messages only: machines are told apart by
        /// id.machine.
        std::string hostname;

        /// The node it belongs to, among the nodes of its process (Node::index()):
        /// a subscriber's node is where a publisher's channel to it ends, and
        /// all the subscribers of one node share it (see ReceiverId).
        uint32_t node = 0;
        /// It reaches other machines (Reach::Network): a subscriber that
        /// could not open the node's datagram socket announces no port, and
        /// is still reached — over TCP alone, by what a publisher sends that
        /// way (large messages; a Reliable publisher's, all).
        bool networked = false;
        /// The port its network transport listens (publisher, TCP) or
        /// receives (subscriber, UDP: its node's socket) on; 0 when it has none.
        uint16_t net_port = 0;
        /// For an endpoint on another machine: the address its announcement
        /// came from, which is where that port is reached.  An endpoint
        /// announces no address of its own — a machine cannot tell which of
        /// its addresses a given peer reaches, and an announced address
        /// would send traffic wherever a packet says.  Any for endpoints of
        /// this machine.
        platform::Ipv4Address net_address;

        bool operator==(const TopicEndpoint &) const = default;
    };

} // namespace lux::communication::discovery
