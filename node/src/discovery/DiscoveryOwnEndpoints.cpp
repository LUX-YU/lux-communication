/// DiscoveryService: the endpoints this process announces — announcing, repeating, withdrawing.
#include "lux/communication/discovery/DiscoveryServiceImpl.hpp"

namespace lux::communication::discovery
{
    std::vector<TopicEndpoint> DiscoveryService::Impl::ownEndpoints()
    {
        std::lock_guard<std::mutex> lck(own_mutex);
        std::vector<TopicEndpoint> eps;
        eps.reserve(own_endpoints.size());
        for (auto &own : own_endpoints)
            eps.push_back(own.endpoint);
        return eps;
    }

    void DiscoveryService::Impl::scheduleRepeats(const TopicEndpoint &ep)
    {
        if (kAnnounceRepeats > 1)
            announce_repeats.push_back({ep.id.index, kAnnounceRepeats - 1, steady_clock::now() + kAnnounceInterval});
    }

    steady_clock::time_point DiscoveryService::Impl::sendDueRepeats()
    {
        std::lock_guard<std::mutex> sending(own_send_mutex);
        // Read here, not taken from the start of the round: sending the
        // heartbeats before can take a while (one datagram per endpoint).
        const auto now = steady_clock::now();
        std::vector<TopicEndpoint> due;
        auto next = steady_clock::time_point::max();
        {
            std::lock_guard<std::mutex> lck(own_mutex);
            for (auto it = announce_repeats.begin(); it != announce_repeats.end();)
            {
                if (it->due > now)
                {
                    next = std::min(next, it->due);
                    ++it;
                    continue;
                }
                auto own = std::find_if(own_endpoints.begin(), own_endpoints.end(),
                                        [index = it->index](const Own &o) { return o.endpoint.id.index == index; });
                if (own == own_endpoints.end())
                {
                    it = announce_repeats.erase(it); // withdrawn meanwhile
                    continue;
                }
                due.push_back(own->endpoint);
                if (--it->left == 0)
                {
                    it = announce_repeats.erase(it);
                    continue;
                }
                it->due = now + kAnnounceInterval;
                next = std::min(next, it->due);
                ++it;
            }
        }
        for (auto &ep : due)
            multicast->send(toPacket(PacketType::Announce, ep));
        return next;
    }

    // ════════════════════════════════════════════════════════════════════════════
    //  Announce / Withdraw
    // ════════════════════════════════════════════════════════════════════════════

    EndpointId DiscoveryService::announce(TopicEndpoint endpoint)
    {
        endpoint.domain_id = impl_->domain_id;
        endpoint.hostname = impl_->my_hostname;

        const bool net = impl_->multicastActive();
        {
            std::lock_guard<std::mutex> lck(impl_->own_mutex);
            endpoint.id = EndpointId{impl_->machine, impl_->me, impl_->next_index++};
            // The repeats are on the list before the registry changes: the
            // change wakes the worker, which then sees them too.
            if (net)
                impl_->scheduleRepeats(endpoint);
            impl_->registerOwn(impl_->own_endpoints.emplace_back(Impl::Own{-1, endpoint}));
        }

        if (net)
        {
            impl_->multicast->send(toPacket(PacketType::Announce, endpoint));
            if (!impl_->registry)
                impl_->wakeWorker(); // nothing else does (see above)
        }
        return endpoint.id;
    }

    void DiscoveryService::notifyUpdated(const EndpointId &id)
    {
        std::lock_guard<std::mutex> lck(impl_->own_mutex);
        for (auto &own : impl_->own_endpoints)
        {
            if (own.endpoint.id == id)
            {
                // False when the entry was reclaimed; refreshRegistrations()
                // re-announces it, which tells peers at least as much.
                if (impl_->registry)
                    (void)impl_->registry->touch(own.slot, own.endpoint);
                return;
            }
        }
    }

    void DiscoveryService::withdraw(const EndpointId &id)
    {
        // A heartbeat or a repeat about it that is under way goes out first.
        std::lock_guard<std::mutex> sending(impl_->own_send_mutex);
        TopicEndpoint endpoint;
        {
            std::lock_guard<std::mutex> lck(impl_->own_mutex);
            auto &v = impl_->own_endpoints;
            auto it = std::find_if(v.begin(), v.end(),
                                   [&id](const auto &own)
                                   { return own.endpoint.id == id; });
            if (it == v.end())
                return;

            if (impl_->registry)
                (void)impl_->registry->withdraw(it->slot, it->endpoint);
            endpoint = std::move(it->endpoint);
            v.erase(it);
        }

        if (impl_->multicastActive())
            impl_->multicast->send(toPacket(PacketType::Withdraw, endpoint));
    }
} // namespace lux::communication::discovery
