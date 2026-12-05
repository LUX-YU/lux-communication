#pragma once
/// DiscoveryService::Impl — what the discovery service of a domain holds, and
/// the functions its parts are made of.  Defined here because they are
/// implemented in several files:
///
///   DiscoveryService.cpp        the instances, the worker thread, start / stop, lookup
///   DiscoveryListeners.cpp      delivering events; adding and removing listeners
///   DiscoveryMachineSide.cpp    this machine: the SHM registry (peers, our registrations)
///   DiscoveryNetworkSide.cpp    other machines: multicast packets, expiry, withdrawals
///   DiscoveryOwnEndpoints.cpp   what this process announces, repeats, withdraws

#include "lux/communication/discovery/DiscoveryService.hpp"

#include "lux/communication/discovery/ShmRegistry.hpp"
#include "lux/communication/discovery/MulticastAnnouncer.hpp"
#include "lux/communication/discovery/DiscoveryPacket.hpp"
#include "lux/communication/discovery/FixedString.hpp"
#include "lux/communication/platform/Process.hpp"
#include "lux/communication/platform/SharedMemory.hpp"
#include "lux/communication/transport/ShmReclaim.hpp"
#include "lux/communication/detail/Hash.hpp"
#include "lux/communication/detail/EventCount.hpp"
#include "lux/communication/Report.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lux::communication::discovery
{
    using std::chrono::steady_clock;

    // ── Same-machine (SHM registry) ──

    /// How often registry heartbeats are refreshed and stale entries
    /// collected.  Between ticks the worker sleeps in the kernel and is
    /// woken only when the registry actually changes.
    constexpr auto kMaintenancePeriod = std::chrono::seconds{1};

    /// A registry entry whose owner process is gone (crashed) is removed
    /// once its heartbeat is this old: two missed refreshes.
    constexpr auto kStaleEntryTimeout = std::chrono::seconds{2};

    /// An entry this quiet is removed even though its process seems to
    /// exist: it may be one we cannot see (another PID namespace).  A live
    /// owner notices and registers again.
    constexpr auto kAbandonedEntryTimeout = std::chrono::seconds{60};

    // ── Other machines (LAN multicast) ──

    constexpr auto kHeartbeatInterval = std::chrono::milliseconds{2000};
    constexpr auto kPeerTimeout = std::chrono::milliseconds{6000};

    /// UDP is lossy: announcements are repeated.  The first goes out where
    /// the endpoint is announced, the others from the worker thread, so
    /// that creating an endpoint never waits for them.
    constexpr int kAnnounceRepeats = 3;
    constexpr auto kAnnounceInterval = std::chrono::milliseconds{50};

    // ── DiscoveryPacket <-> TopicEndpoint (the only place the wire format is read / written) ──

    DiscoveryPacket toPacket(PacketType type, const TopicEndpoint &ep);
    TopicEndpoint fromPacket(const DiscoveryPacket &pkt);

    struct DiscoveryService::Impl
    {
        const size_t domain_id;
        const platform::ProcessId me = platform::currentProcess();
        const std::string my_hostname = platform::currentHostname();

        /// None on a platform without named shared memory: there only other
        /// machines are found.
        std::optional<ShmRegistry> registry;
        /// Ours: the registry's, or without one a machine of our own.
        const MachineId machine;

        std::thread worker;
        std::atomic<bool> running{false};

        /// Where the worker sleeps when there is no registry to wait on.
        std::mutex sleep_mutex;
        std::condition_variable sleep_cv;
        bool wake_requested = false; ///< wakeWorker() was called (sleep_mutex)

        /// LAN multicast.  Off until enableNetwork(): binding the multicast
        /// socket is what makes desktop firewalls prompt, so processes that
        /// only talk within the machine never touch it.  `multicast` is set
        /// once, before net_enabled, and stays until the service goes.
        std::atomic<bool> net_enabled{false};
        std::unique_ptr<MulticastAnnouncer> multicast;
        std::mutex network_setup_mutex; ///< enableNetwork() one at a time
        communication::detail::WarnOnce network_mismatch; ///< NetworkSettingsIgnored, once


        // ── endpoints announced by this process ──
        struct Own
        {
            int32_t slot; ///< registry slot, -1 while not registered
            TopicEndpoint endpoint;
            communication::detail::WarnOnce unregistered; ///< RegistryFull, again after it was registered
        };
        std::mutex own_mutex;
        std::vector<Own> own_endpoints;
        uint32_t next_index = 1; // EndpointId::index of the next one
        /// Held from choosing which of our endpoints to send packets about
        /// until they are sent (heartbeats, repeats), and by withdraw() over
        /// its own: nothing about an endpoint leaves after its Withdraw.
        /// Taken before own_mutex.
        std::mutex own_send_mutex;

        /// Announcements still to be sent again, by the worker.  (own_mutex)
        struct Repeat
        {
            uint32_t index;                 ///< the endpoint's; dropped once it is withdrawn
            int left;                       ///< sends to go
            steady_clock::time_point due;   ///< the next one
        };
        std::vector<Repeat> announce_repeats;

        // ── event listeners ──
        //
        // Callbacks run without the list's mutex: one may add or remove
        // listeners, and a slow one keeps nobody else from adding theirs
        // (which is what creating an endpoint does).  Events still go out one
        // at a time, in order (fire_mutex, held while callbacks run).
        // removeListener() returns once the listener's callback is not
        // running — unless called from a callback, which is then the running one.
        struct Listener
        {
            uint64_t id;
            std::string topic; // "" = every topic
            DiscoveryCallback callback;
            bool removed = false; ///< (listener_mutex)
        };
        std::mutex listener_mutex;
        std::vector<std::shared_ptr<Listener>> listeners;
        uint64_t next_listener_id = 1;
        std::mutex fire_mutex;
        /// The listener whose callback runs now, 0 = none.  (Written with
        /// listener_mutex held; removeListener() waits for it to change.)
        std::atomic<uint64_t> calling{0};
        /// The thread delivering events now.
        std::atomic<std::thread::id> firing_thread{};

        // ── peers on this machine, as last seen in the SHM registry ──
        // Owned by the worker thread (seeded in start() before it runs).
        uint64_t registry_generation = 0;
        bool rescan_machine_peers = false; ///< diff the registry even if its generation did not move
        std::map<int32_t, RegistryEntry> machine_peers; // slot → entry

        // ── peers on other machines, from multicast ──
        struct NetworkPeer
        {
            TopicEndpoint endpoint;
            steady_clock::time_point last_seen;
        };
        std::mutex network_mutex;
        std::map<EndpointId, NetworkPeer> network_peers;
        /// Endpoints of other machines that withdrew, and when: what still
        /// arrives of them (sent before the withdrawal, or overtaken by it)
        /// does not bring them back.  Kept as long as a peer is kept without
        /// a heartbeat, twice over.  (network_mutex)
        std::map<EndpointId, steady_clock::time_point> withdrawn;

        Impl(size_t domain_id_, std::optional<ShmRegistry> registry_)
            : domain_id(domain_id_), registry(std::move(registry_)),
              machine(registry ? registry->machine() : MachineId::draw()) {}

        /// Whether @p id is one of this process's own endpoints.
        bool ours(const EndpointId &id) const { return id.machine == machine && id.process == me; }

        bool multicastActive() const;

        std::vector<TopicEndpoint> ownEndpoints();

        void fire(DiscoveryEventType type, const TopicEndpoint &ep);

        // ── worker thread ──
        void workerLoop();

        /// Have the worker send @p ep's announcement again, kAnnounceRepeats - 1
        /// times.  With own_mutex held.
        void scheduleRepeats(const TopicEndpoint &ep);

        /// Send the repeats that are due; returns when the next one is.
        steady_clock::time_point sendDueRepeats();

        /// Until the registry changes, stop() is called or @p timeout passes.
        void sleepFor(std::chrono::milliseconds timeout);

        /// Interrupt sleepFor() (stop() calls it after clearing running).
        void wakeWorker();

        // ── same-machine discovery: turn registry changes into events ──
        //
        // Every endpoint on this machine lives in the SHM registry, so diffing
        // it is all it takes to discover local peers — no sockets involved.
        void pollRegistry(bool fire_events);

        // ── keeping our own registrations ──

        /// Put @p own in the registry (again).  Call with own_mutex held.
        void registerOwn(Own &own);

        /// Refresh the heartbeat of everything this process announced.
        ///
        /// A heartbeat that fails means the collector reclaimed the entry
        /// while this process was stopped for too long.  Other processes
        /// have torn down their side of every connection to us by now, so
        /// what we believe about them is stale as well: forget it all first
        /// (listeners drop their transports), then register again, and both
        /// sides rediscover each other as if we had just started.
        void refreshRegistrations();

        // ── cross-machine discovery ──

        void startMulticast();

        /// @p from: the address the packet came from.
        void onPacket(const DiscoveryPacket &pkt, platform::Ipv4Address from);

        /// Drop peers on other machines that stopped sending heartbeats.
        void expireNetworkPeers();
    };
} // namespace lux::communication::discovery
