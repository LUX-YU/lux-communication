#include "lux/communication/discovery/MulticastAnnouncer.hpp"

#include <chrono>
#include <string>

#include "lux/communication/Report.hpp"

namespace lux::communication::discovery
{
    MulticastAnnouncer::MulticastAnnouncer(const MulticastConfig &config) : config_(config)
    {
        // One socket to send from, for as long as discovery runs.  Packets
        // leave by the configured interface, reach the other processes of
        // this machine as well, and stay in this network.
        const bool ok = tx_.open() &&
                        (config_.local_address.isAny() || tx_.setMulticastInterface(config_.local_address)) &&
                        tx_.setMulticastLoop(true) && tx_.setMulticastTtl(1);
        if (!ok)
        {
            communication::detail::report(DiagnosticCode::MulticastSendFailed, {},
                                          "interface " + config_.local_address.toString());
            tx_.close();
        }
    }

    MulticastAnnouncer::~MulticastAnnouncer()
    {
        stopListening();
    }

    // ──────── Send ────────

    void MulticastAnnouncer::send(const DiscoveryPacket &pkt)
    {
        if (!tx_.isValid())
            return; // said so when it was set up
        // A datagram that cannot go now is like one lost on the way: the
        // heartbeats repeat everything.
        (void)tx_.sendTo(&pkt, sizeof(pkt), platform::Ipv4Endpoint{config_.group, config_.port});
    }

    // ──────── Receive ────────

    void MulticastAnnouncer::startListening(PacketCallback callback)
    {
        if (listening_.exchange(true))
            return; // already running

        listen_thread_ = std::thread([this, cb = std::move(callback)]()
                                     { listenLoop(cb); });
    }

    void MulticastAnnouncer::stopListening()
    {
        if (!listening_.exchange(false))
            return;
        if (listen_thread_.joinable())
            listen_thread_.join();
    }

    void MulticastAnnouncer::listenLoop(PacketCallback callback)
    {
        // Every process of the machine listens on the same port: shared.
        platform::UdpSocket rx;
        if (!rx.bind({platform::Ipv4Address::any(), config_.port}, /*shared=*/true) ||
            !rx.joinGroup(config_.group, config_.local_address))
        {
            // Nothing would ever arrive: say so instead of listening to nothing.
            communication::detail::report(DiagnosticCode::MulticastListenFailed, {},
                         config_.group.toString() + ":" + std::to_string(config_.port) + " on interface " +
                             config_.local_address.toString());
            return;
        }
        rx.setNonBlocking(true); // what waitReadable() saw may be gone by the time it is read

        alignas(DiscoveryPacket) char buffer[sizeof(DiscoveryPacket) + 1];
        while (listening_.load(std::memory_order_relaxed))
        {
            // A short wait, so that stopListening() is noticed.
            if (!rx.waitReadable(std::chrono::milliseconds{200}))
                continue;

            platform::Ipv4Endpoint from;
            const int received = rx.recvFrom(buffer, sizeof(buffer), from);
            if (received != static_cast<int>(sizeof(DiscoveryPacket)))
                continue; // nothing, or not one of ours

            const auto &pkt = *reinterpret_cast<const DiscoveryPacket *>(buffer);
            if (!isValidPacket(pkt))
                continue;

            callback(pkt, from.addr);
        }
    }

} // namespace lux::communication::discovery
