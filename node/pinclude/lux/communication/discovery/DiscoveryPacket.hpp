#pragma once
#include <cstdint>
#include <cstring>

namespace lux::communication::discovery {

// ──────── Constants ────────

static constexpr uint32_t    kDiscoveryMagic = 0x4C584450; // "LXDP"
// (The group and port are NodeOptions::Network.)

/// Bumped whenever the packet below changes.  2: endpoints announce their encodings.
/// 3: endpoints are known by machine id and process start, not by hostname.
/// 4: an endpoint announces its port only; its address is where the packet came from.
/// 5: an endpoint names its node, and says whether it reaches other machines.
static constexpr uint8_t     kDiscoveryVersion = 5;

/// DiscoveryPacket::flags: TopicEndpoint::networked.
static constexpr uint8_t     kPacketNetworked = 0x01;

// ──────── Packet type ────────

enum class PacketType : uint8_t {
    Announce  = 1,   // Publisher/Subscriber is available
    Withdraw  = 2,   // Publisher/Subscriber is going away
    Heartbeat = 5,   // Periodic liveness beacon; also announces to late joiners
};

// ──────── Wire format (392 bytes, fits in one UDP datagram) ────────

#pragma pack(push, 1)
struct DiscoveryPacket {
    uint32_t magic           = kDiscoveryMagic;
    uint8_t  version         = kDiscoveryVersion;
    uint8_t  type            = 0;      // PacketType
    uint8_t  role            = 0;      // discovery::Role (1=Pub, 2=Sub)
    uint8_t  flags           = 0;      // kPacketNetworked

    uint64_t domain_id       = 0;
    uint64_t type_hash       = 0;

    // TopicEndpoint::id
    uint64_t machine_id      = 0;
    uint32_t pid             = 0;
    uint32_t endpoint_index  = 0;
    uint64_t process_start   = 0;

    uint16_t net_port        = 0;      // TopicEndpoint::net_port (0 = none)
    uint16_t reserved2       = 0;
    uint32_t node            = 0;      // TopicEndpoint::node

    char     topic_name[240]   = {};
    char     hostname[64]      = {}; // for messages only

    uint64_t encodings[4]    = {};     // TopicEndpoint::encodings
};
#pragma pack(pop)

static_assert(sizeof(DiscoveryPacket) == 392, "DiscoveryPacket must be exactly 392 bytes");

/// Quick validation of a received packet.
inline bool isValidPacket(const DiscoveryPacket& pkt) {
    return pkt.magic == kDiscoveryMagic && pkt.version == kDiscoveryVersion;
}

} // namespace lux::communication::discovery
