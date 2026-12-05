/// DiscoveryService, other machines: multicast packets, expiry, the network switch.
#include "lux/communication/discovery/DiscoveryServiceImpl.hpp"

namespace lux::communication::discovery
{
    DiscoveryPacket toPacket(PacketType type, const TopicEndpoint &ep)
    {
        DiscoveryPacket pkt{};
        pkt.type = static_cast<uint8_t>(type);
        pkt.role = static_cast<uint8_t>(ep.role);
        pkt.domain_id = ep.domain_id;
        pkt.type_hash = ep.type_hash;
        static_assert(sizeof(pkt.encodings) == sizeof(ep.encodings));
        std::memcpy(&pkt.encodings, ep.encodings.data(), sizeof(pkt.encodings));
        pkt.machine_id = ep.id.machine.value;
        pkt.pid = ep.id.process.pid;
        pkt.process_start = ep.id.process.start;
        pkt.endpoint_index = ep.id.index;
        copyFixed(pkt.topic_name, ep.topic_name);
        pkt.net_port = ep.net_port;
        pkt.node = ep.node;
        pkt.flags = ep.networked ? kPacketNetworked : 0;
        copyFixed(pkt.hostname, ep.hostname);
        return pkt;
    }

    TopicEndpoint fromPacket(const DiscoveryPacket &pkt)
    {
        TopicEndpoint ep;
        ep.topic_name = readFixed(pkt.topic_name);
        ep.type_hash = pkt.type_hash;
        std::memcpy(ep.encodings.data(), &pkt.encodings, sizeof(pkt.encodings));
        ep.role = static_cast<Role>(pkt.role);
        ep.domain_id = pkt.domain_id;
        ep.id = EndpointId{MachineId{pkt.machine_id}, platform::ProcessId{pkt.pid, pkt.process_start},
                           pkt.endpoint_index};
        ep.hostname = readFixed(pkt.hostname);
        ep.net_port = pkt.net_port;
        ep.node = pkt.node;
        ep.networked = (pkt.flags & kPacketNetworked) != 0;
        return ep;
    }

    void DiscoveryService::Impl::startMulticast()
    {
        multicast->startListening(
            [this](const DiscoveryPacket &pkt, platform::Ipv4Address from)
            {
                onPacket(pkt, from);
            });

        // Endpoints registered before the network came up only exist in
        // the SHM registry; announce them to other hosts now (the
        // repeats follow from the worker, which is told so).
        std::vector<TopicEndpoint> eps;
        {
            std::lock_guard<std::mutex> sending(own_send_mutex);
            {
                std::lock_guard<std::mutex> lck(own_mutex);
                for (auto &own : own_endpoints)
                {
                    eps.push_back(own.endpoint);
                    scheduleRepeats(own.endpoint);
                }
            }
            for (auto &ep : eps)
                multicast->send(toPacket(PacketType::Announce, ep));
        }
        if (!eps.empty())
            wakeWorker();
    }

    void DiscoveryService::Impl::onPacket(const DiscoveryPacket &pkt, platform::Ipv4Address from)
    {
        if (pkt.domain_id != domain_id)
            return;

        TopicEndpoint ep = fromPacket(pkt);

        // Peers of our machine (ourselves included) are tracked through
        // the SHM registry.  Multicast is only for the others, so the two
        // sources can never disagree about the same endpoint.  (Without a
        // registry the machine is this process alone: other processes on
        // the same device come in here, like other machines.)
        if (ep.id.machine == machine)
            return;

        // An endpoint announces the port of its network transport, not an
        // address: a machine cannot tell which of its addresses a given
        // peer reaches.  The one this packet came from is one that does.
        ep.net_address = from;

        const EndpointId key = ep.id;

        switch (static_cast<PacketType>(pkt.type))
        {
        case PacketType::Announce:
        case PacketType::Heartbeat:
        {
            bool is_new;
            {
                std::lock_guard<std::mutex> lck(network_mutex);
                // Withdrawn: a heartbeat or a repeat sent before the
                // withdrawal, or overtaken by it on the way.  An endpoint
                // id is never used again, so it stays withdrawn.
                if (withdrawn.contains(key))
                    break;
                auto [it, inserted] = network_peers.try_emplace(std::move(key));
                it->second = NetworkPeer{ep, steady_clock::now()};
                is_new = inserted;
            }
            if (is_new)
                fire(DiscoveryEventType::EndpointDiscovered, ep);
            break;
        }
        case PacketType::Withdraw:
        {
            bool removed;
            {
                std::lock_guard<std::mutex> lck(network_mutex);
                removed = network_peers.erase(key) > 0;
                withdrawn[key] = steady_clock::now();
            }
            if (removed)
                fire(DiscoveryEventType::EndpointLost, ep);
            break;
        }
        }
    }

    void DiscoveryService::Impl::expireNetworkPeers()
    {
        const auto now = steady_clock::now();
        std::vector<TopicEndpoint> expired;
        {
            std::lock_guard<std::mutex> lck(network_mutex);
            std::erase_if(network_peers, [&](const auto &kv)
                          {
                              if (now - kv.second.last_seen <= kPeerTimeout)
                                  return false;
                              expired.push_back(kv.second.endpoint);
                              return true;
                          });
            std::erase_if(withdrawn, [&](const auto &kv) { return now - kv.second > 2 * kPeerTimeout; });
        }
        for (auto &ep : expired)
            fire(DiscoveryEventType::EndpointLost, ep);
    }

    void DiscoveryService::enableNetwork(const NodeOptions::Network &options)
    {
        const MulticastConfig config{options.discovery_group, options.discovery_port, options.local_address};
        {
            std::lock_guard<std::mutex> lck(impl_->network_setup_mutex);
            if (impl_->multicast)
            {
                if (impl_->multicast->config() != config && impl_->network_mismatch.first())
                {
                    const auto &now = impl_->multicast->config();
                    communication::detail::report(DiagnosticCode::NetworkSettingsIgnored, {},
                                 "in use: " + now.group.toString() + ":" + std::to_string(now.port) + " on " +
                                     now.local_address.toString() + ", asked for: " + config.group.toString() + ":" +
                                     std::to_string(config.port) + " on " + config.local_address.toString());
                }
                return; // already enabled
            }
            impl_->multicast = std::make_unique<MulticastAnnouncer>(config);
            impl_->net_enabled.store(true, std::memory_order_release);
        }

        if (impl_->running.load())
            impl_->startMulticast();
    }

    bool DiscoveryService::networkEnabled() const
    {
        return impl_->net_enabled.load();
    }
} // namespace lux::communication::discovery
