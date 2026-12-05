#pragma once
#include <string>
#include <string_view>
#include <vector>
#include <functional>
#include <cstdint>
#include <memory>
#include <lux/communication/NodeOptions.hpp>
#include <lux/communication/visibility.h>
#include <lux/communication/ShmError.hpp>
#include <lux/communication/discovery/TopicEndpoint.hpp>

namespace lux::communication::discovery
{
    enum class DiscoveryEventType
    {
        EndpointDiscovered, ///< A matching endpoint appeared.
        EndpointUpdated,    ///< A known endpoint called notifyUpdated(); its record is unchanged.
        EndpointLost,       ///< A known endpoint went away (withdrawn or timed out).
    };

    struct DiscoveryEvent
    {
        DiscoveryEventType type;
        TopicEndpoint endpoint;
    };

    using DiscoveryCallback = std::function<void(const DiscoveryEvent &)>;

    /// Finds the publishers and subscribers of a topic.  One instance per
    /// domain_id (singleton).
    ///
    /// Endpoints on this machine are discovered through a shared-memory
    /// registry: no sockets, and changes are pushed to every process as they
    /// happen.  Endpoints on other machines are discovered through LAN
    /// multicast, which is opt-in via enableNetwork() because binding the
    /// multicast socket makes desktop firewalls ask for network permission.
    ///
    /// On a platform without named shared memory (Android) there is no
    /// registry: every process is a machine of its own (see MachineId), and
    /// finds the other processes of the device over the network, as it finds
    /// other machines.
    class LUX_COMMUNICATION_PUBLIC DiscoveryService
    {
    public:
        /// The service for @p domain_id, created on first use.
        ///
        /// Fails when the machine-wide registry cannot be opened on a
        /// platform that has named shared memory; a failure is not
        /// remembered, the next call tries again.  The pointer is valid for
        /// the rest of the process.
        [[nodiscard]] static ShmResult<DiscoveryService *> getInstance(size_t domain_id = 0);

        /// Whether there is a registry in shared memory through which the
        /// processes of this machine find each other: false exactly when the
        /// platform has no shared memory (Android), where they find each
        /// other over the network, as other machines do.
        bool hasMachineRegistry() const;

        ~DiscoveryService();

        // ──── Announce / Withdraw ────

        /// Register a local endpoint.  The caller fills what it is
        /// (topic_name, type_name, type_hash, role); who and where it is
        /// (domain_id, id, hostname) is filled in here.
        /// Returns the id the endpoint was given — TopicEndpoint::id as peers
        /// see it, and the handle for notifyUpdated() / withdraw().
        EndpointId announce(TopicEndpoint endpoint);

        /// Tell same-machine peers that something about this endpoint changed
        /// (e.g. a transport to one of them is now ready).  They receive an
        /// EndpointUpdated event.
        void notifyUpdated(const EndpointId &id);

        /// Withdraw a previously announced endpoint.
        void withdraw(const EndpointId &id);

        /// The machine this process is on, as far as discovery is concerned:
        /// the endpoints of the same machine are reached through shared
        /// memory (see MachineId).
        MachineId machine() const;

        // ──── Lookup ────

        /// Currently known endpoints of @p role on @p topic, excluding this
        /// process (any type when type_hash == 0).
        std::vector<TopicEndpoint> lookup(std::string_view topic, Role role,
                                          uint64_t type_hash = 0) const;

        // ──── Event listeners ────

        /// Subscribe to discovery events for a topic ("" = every topic).
        /// Callbacks run on discovery threads, one event at a time, without
        /// any lock of ours held: a callback may add and remove listeners.
        /// Returns a listener ID.
        uint64_t addListener(const std::string &topic_name, DiscoveryCallback callback);

        /// Remove a previously registered listener.  Does not return while
        /// the listener's callback is running — unless called from a
        /// callback, which then is the one running.
        void removeListener(uint64_t listener_id);

        // ──── Lifecycle ────

        /// Start discovery: the thread that watches the registry (where there
        /// is one) and sends the heartbeats.  Opens no sockets unless
        /// enableNetwork() was called.
        void start();

        /// Turn on LAN multicast discovery (other machines), on the group,
        /// port and interface  options name.  Sticky for the lifetime of the
        /// service: the first call decides, a later one with other settings
        /// is reported and changes nothing.  May be called before or after
        /// start().  Already-registered endpoints are announced.
        void enableNetwork(const NodeOptions::Network &options);

        /// Whether enableNetwork() has been called.
        bool networkEnabled() const;

        /// Stop everything and withdraw all local endpoints.
        void stop();

    private:
        struct Impl;
        explicit DiscoveryService(std::unique_ptr<Impl> impl);
        DiscoveryService(const DiscoveryService &) = delete;
        DiscoveryService &operator=(const DiscoveryService &) = delete;

        std::unique_ptr<Impl> impl_;
    };

} // namespace lux::communication::discovery
