#pragma once
#include <atomic>
#include <functional>
#include <thread>

#include <lux/communication/platform/Ipv4.hpp>
#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/visibility.h>
#include "DiscoveryPacket.hpp"

namespace lux::communication::discovery {

/// Where discovery packets travel (see NodeOptions::Network).
struct MulticastConfig {
    platform::Ipv4Address group;
    uint16_t              port = 0;
    /// The interface packets leave by and the group is joined on (any: the
    /// system's choice).
    platform::Ipv4Address local_address;

    bool operator==(const MulticastConfig&) const = default;
};

/// Sends and receives discovery packets on the LAN by UDP multicast.
class LUX_COMMUNICATION_PUBLIC MulticastAnnouncer {
public:
    explicit MulticastAnnouncer(const MulticastConfig& config);
    ~MulticastAnnouncer();

    MulticastAnnouncer(const MulticastAnnouncer&) = delete;
    MulticastAnnouncer& operator=(const MulticastAnnouncer&) = delete;

    const MulticastConfig& config() const { return config_; }

    // ──── Send ────

    /// Multicast @p pkt once.  Thread-safe.
    void send(const DiscoveryPacket& pkt);

    // ──── Receive ────

    /// @p from: the address the packet came from.
    using PacketCallback = std::function<void(const DiscoveryPacket& pkt, platform::Ipv4Address from)>;

    /// Start a background thread that listens for packets.
    void startListening(PacketCallback callback);

    /// Stop the background listener.
    void stopListening();


private:
    void listenLoop(PacketCallback callback);

    const MulticastConfig config_;
    platform::UdpSocket   tx_; ///< what packets are sent from

    std::thread       listen_thread_;
    std::atomic<bool> listening_{false};
};

} // namespace lux::communication::discovery
