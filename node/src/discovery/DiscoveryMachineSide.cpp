/// DiscoveryService, this machine: peers and our own registrations in the SHM registry.
#include "lux/communication/discovery/DiscoveryServiceImpl.hpp"

namespace lux::communication::discovery
{
    void DiscoveryService::Impl::pollRegistry(bool fire_events)
    {
        if (!registry)
            return;
        const uint64_t gen = registry->generation();
        if (fire_events && gen == registry_generation && !rescan_machine_peers)
            return;
        registry_generation = gen; // read before the snapshot: never miss a change
        rescan_machine_peers = false;

        auto current = registry->snapshot();
        std::erase_if(current, [&](const auto &kv)
                      { return ours(kv.second.endpoint.id); });

        if (!fire_events)
        {
            machine_peers = std::move(current);
            return;
        }

        // A slot reused by a different endpoint between two polls shows up
        // as changed content: report the old one lost, the new one found.
        std::vector<TopicEndpoint> lost, found, updated;
        for (auto &[slot, old] : machine_peers)
        {
            auto it = current.find(slot);
            if (it == current.end() || it->second.endpoint != old.endpoint)
                lost.push_back(old.endpoint);
        }
        for (auto &[slot, cur] : current)
        {
            auto it = machine_peers.find(slot);
            if (it == machine_peers.end() || it->second.endpoint != cur.endpoint)
                found.push_back(cur.endpoint);
            else if (it->second.revision != cur.revision)
                updated.push_back(cur.endpoint);
        }
        machine_peers = std::move(current);

        for (auto &ep : lost)
            fire(DiscoveryEventType::EndpointLost, ep);
        for (auto &ep : found)
            fire(DiscoveryEventType::EndpointDiscovered, ep);
        for (auto &ep : updated)
            fire(DiscoveryEventType::EndpointUpdated, ep);
    }

    void DiscoveryService::Impl::registerOwn(Own &own)
    {
        if (!registry)
            return; // stays at -1: nobody on this machine to tell
        own.slot = registry->announce(own.endpoint);
        if (own.slot >= 0)
            own.unregistered.rearm();
        else
        {
            uint64_t again = 0;
            if (own.unregistered.first(again))
                communication::detail::report(DiagnosticCode::RegistryFull, {{}, own.endpoint.topic_name},
                                              communication::detail::WarnOnce::since(again));
        }
    }

    void DiscoveryService::Impl::refreshRegistrations()
    {
        if (!registry)
            return;

        bool reclaimed = false;
        {
            std::lock_guard<std::mutex> lck(own_mutex);
            for (auto &own : own_endpoints)
            {
                if (own.slot >= 0 && !registry->heartbeat(own.slot, own.endpoint))
                {
                    own.slot = -1;
                    reclaimed = true;
                }
            }
        }

        if (reclaimed)
        {
            const auto forgotten = std::exchange(machine_peers, {});
            for (auto &[slot, entry] : forgotten)
                fire(DiscoveryEventType::EndpointLost, entry.endpoint);
            rescan_machine_peers = true;
        }

        // Also retries endpoints that found the registry full earlier.
        std::lock_guard<std::mutex> lck(own_mutex);
        for (auto &own : own_endpoints)
        {
            if (own.slot < 0)
                registerOwn(own);
        }
    }
} // namespace lux::communication::discovery
