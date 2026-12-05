#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include <lux/communication/visibility.h>
#include <lux/communication/ShmError.hpp>
#include <lux/communication/discovery/TopicEndpoint.hpp>
#include "ShmRegistryDefs.hpp"

namespace lux::communication::platform { class SharedMemorySegment; }

namespace lux::communication::discovery {

/// An occupied registry slot, as returned by ShmRegistry::snapshot().
struct RegistryEntry {
    TopicEndpoint endpoint;
    uint32_t      revision = 0;   ///< Bumped each time the owner calls touch().
};

/// Cross-process discovery registry backed by a shared memory segment.
/// Every process using the same domain_id on this machine sees the same registry.
class LUX_COMMUNICATION_PUBLIC ShmRegistry {
public:
    /// Logical name of the segment backing @p domain_id's registry in this
    /// process's PID namespace (see platform::pidNamespace()).
    static std::string segmentName(size_t domain_id);

    /// Create or open the registry for the given domain.
    ///
    /// The segment lives as long as a process has it open: the last one to
    /// leave removes its name, and the next one makes a fresh registry.  (A
    /// process that dies without leaving is never counted out, so after a
    /// crash the name stays — which costs the segment's size, nothing else.)
    ///
    /// @param max_entries Maximum slots.  Everyone in a domain must ask for
    ///                    the same number.
    /// @return The registry, or MapFailed (no shared memory on this platform /
    ///         no permission), Timeout (its creator never finished setting it
    ///         up) or InvalidHeader (it was made for another @p max_entries).
    [[nodiscard]] static ShmResult<ShmRegistry> open(size_t domain_id,
                                                    size_t max_entries = 1024);
    ~ShmRegistry();

    ShmRegistry(const ShmRegistry&) = delete;
    ShmRegistry& operator=(const ShmRegistry&) = delete;
    ShmRegistry(ShmRegistry&& other) noexcept;
    ShmRegistry& operator=(ShmRegistry&& other) noexcept;

    // ──── Write ────
    //
    // A slot index alone does not say who owns the slot: the collector may
    // have reclaimed it and another process taken it since.  Every call that
    // acts on "my" entry therefore names the endpoint as well, and does
    // nothing (returning false) when the slot no longer holds it.

    /// Register an endpoint. Returns the slot index (>= 0), or -1 if full.
    int32_t announce(const TopicEndpoint& endpoint);

    /// Signal that something about @p owner changed without its record
    /// changing (e.g. a transport to a peer became ready).
    bool touch(int32_t slot, const TopicEndpoint& owner);

    /// Unregister @p owner.
    bool withdraw(int32_t slot, const TopicEndpoint& owner);

    /// Refresh @p owner's heartbeat.  False means the registration is gone
    /// and has to be announced again.
    bool heartbeat(int32_t slot, const TopicEndpoint& owner);

    /// Unregister every entry that carries the given PID: the process's
    /// own, and what a dead process that had the PID before it left.  (By
    /// PID alone on purpose: a registry is of one PID namespace — see
    /// segmentName() — and nothing of a live process shares the caller's PID.)
    void withdrawAll(uint32_t pid);

    // ──── Read ────

    /// Endpoints of @p role on @p topic (any type when type_hash == 0).
    std::vector<TopicEndpoint> lookup(std::string_view topic, Role role,
                                      uint64_t type_hash = 0) const;

    /// Every occupied slot, keyed by slot index.  Taken under the registry
    /// lock so each entry is read consistently.
    std::map<int32_t, RegistryEntry> snapshot();

    /// The machine every endpoint in here lives on: drawn by whoever created
    /// the registry (see MachineId).
    MachineId machine() const;

    /// Current generation counter (incremented on each mutation).
    uint64_t generation() const;

    /// Block until the generation moves past @p known_generation, or timeout.
    /// Returns true on change.
    ///
    /// Sleeps in the kernel and is woken by whichever process mutates the
    /// registry (no polling); any number of threads / processes may wait.
    bool waitForChange(uint64_t known_generation,
                       std::chrono::milliseconds timeout) const;

    /// Advance the generation without touching any entry, waking every waiter
    /// in every process.  Used to interrupt a blocked waitForChange() (e.g. on
    /// shutdown); other waiters simply observe a change with no difference.
    void wakeWaiters();

    // ──── Maintenance ────

    /// Reclaim entries nobody is looking after.  Returns the count reclaimed.
    ///
    /// An entry goes when its heartbeat is older than @p stale_timeout and its
    /// process has ended (crashed, or its ID now belongs to another process:
    /// see platform::processAlive), or older than @p abandoned_timeout
    /// whatever the OS says (the process cannot be seen from here).  A process
    /// that is merely stopped — in a debugger, or with the whole machine
    /// asleep — therefore keeps its entries for up to @p abandoned_timeout,
    /// and if it does lose them it finds out through heartbeat() and
    /// announces again.
    size_t gcStaleEntries(std::chrono::seconds stale_timeout = std::chrono::seconds{2},
                          std::chrono::seconds abandoned_timeout = std::chrono::seconds{60});

private:
    ShmRegistry() = default; // use open()

    void lock();
    void unlock();

    /// Finish a locked mutation: bump the generation if @p changed, unlock,
    /// then notify waiters.
    void commit(bool changed);

    ShmRegistryHeader*          header();
    const ShmRegistryHeader*    header() const;

    TopicEndpointEntry*         entryAt(size_t index);
    const TopicEndpointEntry*   entryAt(size_t index) const;

    int32_t findFreeSlot() const;

    /// The entry in @p slot if it is still @p owner's, else nullptr.  Call with the lock held.
    TopicEndpointEntry*         ownedEntry(int32_t slot, const TopicEndpoint& owner);

    /// Count this process out; the last one takes the segment's name along.
    void leave();

    std::unique_ptr<platform::SharedMemorySegment> shm_;
    size_t domain_id_ = 0;
    bool   joined_ = false; ///< counted in ShmRegistryHeader::attached
};

} // namespace lux::communication::discovery
