#include "lux/communication/discovery/DiscoveryService.hpp"

#include "lux/communication/discovery/DiscoveryServiceImpl.hpp"

namespace lux::communication::discovery
{
    bool DiscoveryService::Impl::multicastActive() const
    {
        return running.load(std::memory_order_relaxed) &&
               net_enabled.load(std::memory_order_acquire);
    }

    void DiscoveryService::Impl::workerLoop()
    {
        auto last_maintenance = steady_clock::now();
        auto last_heartbeat = last_maintenance;

        while (running.load(std::memory_order_relaxed))
        {
            // 1. Same-machine peers: diff the SHM registry when it changes.
            pollRegistry(/*fire_events=*/true);

            auto now = steady_clock::now();
            const bool net = net_enabled.load(std::memory_order_acquire);

            // 2. Keep our registry entries alive; collect dead ones.
            if (now - last_maintenance >= kMaintenancePeriod)
            {
                // If this thread is itself badly late, it was stopped —
                // a debugger, or the whole machine asleep — and every
                // heartbeat it can see looks old for the same reason.
                // Judge nobody on such a tick; they get one to catch up.
                const bool overslept = now - last_maintenance > 3 * kMaintenancePeriod;
                last_maintenance = now;

                refreshRegistrations();
                if (!overslept)
                {
                    if (registry)
                        registry->gcStaleEntries(kStaleEntryTimeout, kAbandonedEntryTimeout);
                    if (net)
                        expireNetworkPeers();
                }
            }

            // 3. Multicast heartbeat: liveness for peers that know us,
            //    discovery for peers that joined after our announcement.
            if (net && now - last_heartbeat >= kHeartbeatInterval)
            {
                last_heartbeat = now;
                std::lock_guard<std::mutex> sending(own_send_mutex);
                for (auto &ep : ownEndpoints())
                    multicast->send(toPacket(PacketType::Heartbeat, ep));
            }

            // 3b. The repeats of recent announcements.
            const auto next_repeat = net ? sendDueRepeats() : steady_clock::time_point::max();

            // 4. Sleep until the registry changes or the next tick is due.
            //    Reactive, not polled: whichever process changes the
            //    registry wakes us, where there is one (stop() does too,
            //    via wakeWaiters(); without a registry, through wake_requested).
            auto wake_at = last_maintenance + kMaintenancePeriod;
            if (net)
            {
                wake_at = std::min(wake_at, last_heartbeat + kHeartbeatInterval);
                wake_at = std::min(wake_at, next_repeat);
            }

            const auto idle = wake_at - steady_clock::now();
            if (idle > steady_clock::duration::zero() &&
                running.load(std::memory_order_relaxed))
            {
                sleepFor(std::chrono::ceil<std::chrono::milliseconds>(idle));
            }
        }
    }

    void DiscoveryService::Impl::sleepFor(std::chrono::milliseconds timeout)
    {
        if (registry)
        {
            registry->waitForChange(registry_generation, timeout);
            return;
        }
        std::unique_lock<std::mutex> lck(sleep_mutex);
        sleep_cv.wait_for(lck, timeout, [this]
                          { return wake_requested || !running.load(std::memory_order_relaxed); });
        wake_requested = false;
    }

    void DiscoveryService::Impl::wakeWorker()
    {
        if (registry)
        {
            registry->wakeWaiters();
            return;
        }
        // Under the lock: the worker either sees the request when it
        // checks, or is already waiting and gets the notification.
        {
            std::lock_guard<std::mutex> lck(sleep_mutex);
            wake_requested = true;
        }
        sleep_cv.notify_all();
    }

    MachineId MachineId::draw()
    {
        // random_device is all it takes where it is random; the clock and the
        // PID keep two processes apart where it is not.
        std::random_device rd;
        uint64_t v = (static_cast<uint64_t>(rd()) << 32) ^ rd();
        v ^= platform::steadyNowNs() * 0x9E3779B97F4A7C15ull;
        v ^= static_cast<uint64_t>(platform::currentPid()) << 21;
        return MachineId{v ? v : 1};
    }

    // ════════════════════════════════════════════════════════════════════════════
    //  Singleton
    // ════════════════════════════════════════════════════════════════════════════

    ShmResult<DiscoveryService *> DiscoveryService::getInstance(size_t domain_id)
    {
        static std::mutex map_mutex;
        static std::unordered_map<size_t, std::unique_ptr<DiscoveryService>> instances;

        std::lock_guard<std::mutex> lck(map_mutex);
        auto it = instances.find(domain_id);
        if (it != instances.end())
            return it->second.get();

        // Without named shared memory there is no registry to open, and no
        // point trying again: the process is a machine of its own (see
        // MachineId), and finds every other one over the network.
        std::optional<ShmRegistry> registry;
        if (platform::kHasNamedSharedMemory)
        {
            // The first thing a process does on this machine's shared memory:
            // clear away what processes that crashed left in it.
            static std::once_flag reclaimed;
            std::call_once(reclaimed, [] { transport::reclaimOrphanedSegments(); });

            // A failure is not remembered: the next caller tries again.
            auto opened = ShmRegistry::open(domain_id);
            if (!opened)
                return shmFailure(opened.error());

            // This process has announced nothing in this domain yet, so an entry
            // carrying our PID was left by a dead process that had the PID before.
            opened->withdrawAll(platform::currentPid());
            registry.emplace(std::move(*opened));
        }

        auto *service = new DiscoveryService(
            std::make_unique<Impl>(domain_id, std::move(registry)));
        instances.emplace(domain_id, std::unique_ptr<DiscoveryService>(service));
        return service;
    }

    DiscoveryService::DiscoveryService(std::unique_ptr<Impl> impl)
        : impl_(std::move(impl)) {}

    bool DiscoveryService::hasMachineRegistry() const
    {
        return impl_->registry.has_value();
    }

    DiscoveryService::~DiscoveryService()
    {
        stop();
    }

    MachineId DiscoveryService::machine() const
    {
        return impl_->machine;
    }

    // ════════════════════════════════════════════════════════════════════════════
    //  Lookup
    // ════════════════════════════════════════════════════════════════════════════

    std::vector<TopicEndpoint> DiscoveryService::lookup(
        std::string_view topic, Role role, uint64_t type_hash) const
    {
        // This machine: the registry (minus ourselves).
        std::vector<TopicEndpoint> results;
        if (impl_->registry)
        {
            results = impl_->registry->lookup(topic, role, type_hash);
            std::erase_if(results, [this](const TopicEndpoint &ep)
                          { return impl_->ours(ep.id); });
        }

        // Other machines: what multicast has told us.  Disjoint from the
        // above, because multicast packets from this host are ignored.
        {
            std::lock_guard<std::mutex> lck(impl_->network_mutex);
            for (auto &[key, peer] : impl_->network_peers)
            {
                const auto &ep = peer.endpoint;
                if (ep.topic_name != topic || ep.role != role)
                    continue;
                if (type_hash != 0 && ep.type_hash != type_hash)
                    continue;
                results.push_back(ep);
            }
        }

        return results;
    }

    // ════════════════════════════════════════════════════════════════════════════
    //  Lifecycle
    // ════════════════════════════════════════════════════════════════════════════

    void DiscoveryService::start()
    {
        if (impl_->running.exchange(true))
            return; // already running

        // Seed the same-machine view without firing events: endpoints that
        // already exist are picked up by callers through lookup().
        impl_->pollRegistry(/*fire_events=*/false);

        if (impl_->net_enabled.load())
            impl_->startMulticast();

        impl_->worker = std::thread([this]
                                    { impl_->workerLoop(); });
    }

    void DiscoveryService::stop()
    {
        if (!impl_->running.exchange(false))
            return; // already stopped

        // The worker may be asleep; wake it so it sees running == false
        // right away.
        impl_->wakeWorker();
        if (impl_->worker.joinable())
            impl_->worker.join();
        if (impl_->net_enabled.load(std::memory_order_acquire))
            impl_->multicast->stopListening();

        // Withdraw everything this process announced.
        std::vector<TopicEndpoint> withdrawn;
        {
            std::lock_guard<std::mutex> lck(impl_->own_mutex);
            for (auto &own : impl_->own_endpoints)
                withdrawn.push_back(std::move(own.endpoint));
            impl_->own_endpoints.clear();
            impl_->announce_repeats.clear();
        }
        if (impl_->registry)
            impl_->registry->withdrawAll(impl_->me.pid);

        if (impl_->net_enabled.load())
        {
            for (auto &ep : withdrawn)
                impl_->multicast->send(toPacket(PacketType::Withdraw, ep));
        }
    }
} // namespace lux::communication::discovery
