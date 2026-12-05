#include "lux/communication/discovery/ShmRegistry.hpp"
#include "lux/communication/detail/CpuRelax.hpp"
#include "lux/communication/discovery/RegistryNotify.hpp"
#include "lux/communication/platform/SharedMemory.hpp"
#include "lux/communication/platform/Process.hpp"
#include "lux/communication/detail/Hash.hpp"
#include "lux/communication/discovery/FixedString.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <thread>
#include <chrono>
#include <utility>
#include <vector>


namespace lux::communication::discovery
{
    // ──────── Entry <-> TopicEndpoint (the only place the SHM layout is read / written) ────────

    namespace
    {
        constexpr uint32_t kActive = static_cast<uint32_t>(EntryStatus::Active);
        constexpr uint32_t kFree = static_cast<uint32_t>(EntryStatus::Free);

        void writeEntry(TopicEndpointEntry &e, const TopicEndpoint &ep)
        {
            e.pid = ep.id.process.pid;
            e.process_start = ep.id.process.start;
            e.topic_name_hash = communication::detail::fnv1a_64(ep.topic_name);
            e.type_hash = ep.type_hash;
            static_assert(sizeof(e.encodings) == sizeof(ep.encodings));
            std::memcpy(e.encodings, ep.encodings.data(), sizeof(e.encodings));
            e.role = static_cast<uint8_t>(ep.role);
            e.networked = ep.networked ? 1 : 0;
            e.reserved[0] = e.reserved[1] = 0;
            e.revision = 0;
            e.endpoint_index = ep.id.index;
            e.net_port = ep.net_port;
            e.reserved2 = 0;
            e.node = ep.node;
            e.reserved3 = 0;
            copyFixed(e.topic_name, ep.topic_name);
            copyFixed(e.type_name, ep.type_name);
        }

        /// Every endpoint in the registry lives on its machine, under its name.
        TopicEndpoint readEntry(const TopicEndpointEntry &e, MachineId machine, size_t domain_id)
        {
            TopicEndpoint ep;
            ep.topic_name = readFixed(e.topic_name);
            ep.type_name = readFixed(e.type_name);
            ep.type_hash = e.type_hash;
            std::memcpy(ep.encodings.data(), e.encodings, sizeof(e.encodings));
            ep.role = static_cast<Role>(e.role);
            ep.domain_id = domain_id; // the registry is the domain's
            ep.id = EndpointId{machine, platform::ProcessId{e.pid, e.process_start}, e.endpoint_index};
            ep.hostname = platform::currentHostname();
            ep.net_port = e.net_port;
            ep.node = e.node;
            ep.networked = e.networked != 0;
            return ep;
        }

        platform::ProcessId ownerOf(const TopicEndpointEntry &e)
        {
            return platform::ProcessId{e.pid, e.process_start};
        }
    } // namespace

    // ──────── Construction / destruction ────────

    std::string ShmRegistry::segmentName(size_t domain_id)
    {
        std::string name = "lux_discovery_v" + std::to_string(kShmRegistryVersion) +
            "_" + std::to_string(domain_id);
        // Its entries are told apart, and found dead, by process ID: so one
        // registry per PID namespace.  Containers that share /dev/shm and not
        // their processes are different machines to each other.
        if (const uint64_t ns = platform::pidNamespace())
        {
            char buf[24];
            std::snprintf(buf, sizeof(buf), "_ns%llx", static_cast<unsigned long long>(ns));
            name += buf;
        }
        return name;
    }

    ShmResult<ShmRegistry> ShmRegistry::open(size_t domain_id, size_t max_entries)
    {
        const std::string shm_name = segmentName(domain_id);
        const size_t total_size = sizeof(ShmRegistryHeader) + max_entries * sizeof(TopicEndpointEntry);

        // Normally the first pass settles it.  It is repeated only when the
        // registry we found is the one its last user is just taking away:
        // that one cannot be joined, and a moment later there is none, so we
        // make it.
        constexpr int kAttempts = 200;
        for (int attempt = 0; attempt < kAttempts; ++attempt)
        {
            ShmRegistry registry;
            registry.domain_id_ = domain_id;
            registry.shm_ = platform::SharedMemorySegment::open(shm_name, total_size, /*create=*/true);
            if (!registry.shm_)
                return shmFailure(ShmError::MapFailed);

            auto *hdr = registry.header();

            if (registry.shm_->wasCreated())
            {
                // First process – initialise the header.
                hdr->version = kShmRegistryVersion;
                hdr->max_entries = static_cast<uint32_t>(max_entries);
                hdr->change_seq.store(0, std::memory_order_relaxed);
                hdr->generation.store(0, std::memory_order_relaxed);
                hdr->spinlock.store(0, std::memory_order_relaxed);
                hdr->attached.store(1, std::memory_order_relaxed);
                hdr->machine_id = MachineId::draw().value;
                registry.joined_ = true;
                // Magic written last with release so all prior writes are visible.
                hdr->magic.store(kShmRegistryMagic, std::memory_order_release);
                return registry;
            }

            // Opened an existing segment – wait for initialisation to finish.
            int spins = 0;
            while (hdr->magic.load(std::memory_order_acquire) != kShmRegistryMagic)
            {
                if (++spins > 100000)
                    return shmFailure(ShmError::Timeout);
                std::this_thread::yield();
            }
            if (hdr->version != kShmRegistryVersion || hdr->max_entries != max_entries)
                return shmFailure(ShmError::InvalidHeader);

            // Count ourselves in, unless it is on its way out.
            uint32_t attached = hdr->attached.load(std::memory_order_acquire);
            while (attached != kRegistryRetired &&
                   !hdr->attached.compare_exchange_weak(attached, attached + 1,
                                                        std::memory_order_acq_rel, std::memory_order_acquire))
            {
            }
            if (attached != kRegistryRetired)
            {
                registry.joined_ = true;
                return registry;
            }

            // Retired: let go of it and give its last user a moment to finish.
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return shmFailure(ShmError::Timeout);
    }

    ShmRegistry::ShmRegistry(ShmRegistry &&other) noexcept
        : shm_(std::move(other.shm_)), domain_id_(other.domain_id_),
          joined_(std::exchange(other.joined_, false))
    {
    }

    ShmRegistry &ShmRegistry::operator=(ShmRegistry &&other) noexcept
    {
        if (this != &other)
        {
            leave();
            shm_ = std::move(other.shm_);
            domain_id_ = other.domain_id_;
            joined_ = std::exchange(other.joined_, false);
        }
        return *this;
    }

    ShmRegistry::~ShmRegistry()
    {
        leave();
    }

    void ShmRegistry::leave()
    {
        if (!shm_)
            return;

        if (joined_)
        {
            // The last one out marks the registry retired — from then on
            // nobody joins it (see open()) — and removes its name, so that
            // the next process starts a new one instead of inheriting this.
            auto &attached = header()->attached;
            uint32_t n = attached.load(std::memory_order_acquire);
            while (n != 0 && n != kRegistryRetired)
            {
                const uint32_t next = n == 1 ? kRegistryRetired : n - 1;
                if (attached.compare_exchange_weak(n, next, std::memory_order_acq_rel,
                                                   std::memory_order_acquire))
                {
                    if (next == kRegistryRetired)
                        shm_->unlink();
                    break;
                }
            }
            joined_ = false;
        }

        shm_.reset();
    }

    // ──────── Spinlock ────────

    void ShmRegistry::lock()
    {
        auto &lk = header()->spinlock;
        auto start = std::chrono::steady_clock::now();

        for (;;)
        {
            // Fast CAS attempt.
            uint32_t expected = 0;
            if (lk.compare_exchange_weak(expected, 1,
                                         std::memory_order_acquire, std::memory_order_relaxed))
            {
                return;
            }

            // Spin with PAUSE / YIELD instructions.
            for (int i = 0; i < 64; ++i)
            {
                lux::communication::detail::cpuRelax();
                expected = 0;
                if (lk.compare_exchange_weak(expected, 1,
                                             std::memory_order_acquire, std::memory_order_relaxed))
                {
                    return;
                }
            }

            std::this_thread::yield();

            // Guard against a crashed lock holder: force-acquire after 2 s.
            if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
            {
                lk.exchange(1, std::memory_order_acquire);
                return;
            }
        }
    }

    void ShmRegistry::unlock()
    {
        header()->spinlock.store(0, std::memory_order_release);
    }

    void ShmRegistry::commit(bool changed)
    {
        // Advance the generation under the lock, notify after releasing it so
        // no syscall is made while other processes spin on the registry lock.
        uint64_t old_generation = 0;
        if (changed)
            old_generation = header()->generation.fetch_add(1, std::memory_order_release);
        unlock();

        if (changed)
            detail::registryNotify(header(), domain_id_, old_generation);
    }

    // ──────── Accessors ────────

    ShmRegistryHeader *ShmRegistry::header()
    {
        return reinterpret_cast<ShmRegistryHeader *>(shm_->data());
    }
    const ShmRegistryHeader *ShmRegistry::header() const
    {
        return reinterpret_cast<const ShmRegistryHeader *>(shm_->data());
    }

    TopicEndpointEntry *ShmRegistry::entryAt(size_t index)
    {
        auto *base = reinterpret_cast<char *>(shm_->data()) + sizeof(ShmRegistryHeader);
        return reinterpret_cast<TopicEndpointEntry *>(base + index * sizeof(TopicEndpointEntry));
    }
    const TopicEndpointEntry *ShmRegistry::entryAt(size_t index) const
    {
        auto *base = reinterpret_cast<const char *>(shm_->data()) + sizeof(ShmRegistryHeader);
        return reinterpret_cast<const TopicEndpointEntry *>(
            base + index * sizeof(TopicEndpointEntry));
    }

    int32_t ShmRegistry::findFreeSlot() const
    {
        uint32_t max = header()->max_entries;
        for (uint32_t i = 0; i < max; ++i)
        {
            if (entryAt(i)->status.load(std::memory_order_relaxed) == kFree)
                return static_cast<int32_t>(i);
        }
        return -1;
    }

    // ──── Write operations ────

    TopicEndpointEntry *ShmRegistry::ownedEntry(int32_t slot, const TopicEndpoint &owner)
    {
        if (slot < 0 || static_cast<uint32_t>(slot) >= header()->max_entries)
            return nullptr;

        auto *e = entryAt(static_cast<size_t>(slot));
        const bool owned = e->status.load(std::memory_order_relaxed) == kActive &&
                           ownerOf(*e) == owner.id.process && e->endpoint_index == owner.id.index &&
                           e->role == static_cast<uint8_t>(owner.role);
        return owned ? e : nullptr;
    }

    int32_t ShmRegistry::announce(const TopicEndpoint &endpoint)
    {
        lock();

        int32_t slot = findFreeSlot();
        if (slot < 0)
        {
            unlock();
            return -1; // registry full
        }

        auto *e = entryAt(static_cast<size_t>(slot));
        writeEntry(*e, endpoint);
        e->heartbeat_ns.store(platform::steadyNowNs(), std::memory_order_relaxed);

        // Mark active last – makes the entry visible to readers.
        e->status.store(kActive, std::memory_order_release);

        commit(/*changed=*/true);
        return slot;
    }

    bool ShmRegistry::touch(int32_t slot, const TopicEndpoint &owner)
    {
        lock();
        auto *e = ownedEntry(slot, owner);
        if (e)
            ++e->revision;
        commit(e != nullptr);
        return e != nullptr;
    }

    bool ShmRegistry::withdraw(int32_t slot, const TopicEndpoint &owner)
    {
        lock();
        auto *e = ownedEntry(slot, owner);
        if (e)
            e->status.store(kFree, std::memory_order_release);
        commit(e != nullptr);
        return e != nullptr;
    }

    bool ShmRegistry::heartbeat(int32_t slot, const TopicEndpoint &owner)
    {
        lock();
        auto *e = ownedEntry(slot, owner);
        if (e)
            e->heartbeat_ns.store(platform::steadyNowNs(), std::memory_order_relaxed);
        commit(/*changed=*/false); // nothing other processes need to react to
        return e != nullptr;
    }

    void ShmRegistry::withdrawAll(uint32_t pid)
    {
        lock();

        uint32_t max = header()->max_entries;
        bool changed = false;

        for (uint32_t i = 0; i < max; ++i)
        {
            auto *e = entryAt(i);
            if (e->status.load(std::memory_order_relaxed) == kActive && e->pid == pid)
            {
                e->status.store(kFree, std::memory_order_relaxed);
                changed = true;
            }
        }

        commit(changed);
    }

    void ShmRegistry::wakeWaiters()
    {
        lock();
        commit(/*changed=*/true);
    }

    // ──────── Read operations ────────

    std::vector<TopicEndpoint> ShmRegistry::lookup(std::string_view topic, Role role,
                                                   uint64_t type_hash) const
    {
        std::vector<TopicEndpoint> results;
        const uint64_t name_hash = communication::detail::fnv1a_64(topic);
        const uint32_t max = header()->max_entries;

        // Under the registry's lock, as snapshot(): a slot that is freed and
        // announced again by another process meanwhile would be read half of
        // one endpoint and half of another.  (The lock lies in the shared
        // memory, not in this object.)
        auto *self = const_cast<ShmRegistry *>(this);
        self->lock();
        struct Unlock
        {
            ShmRegistry *registry;
            ~Unlock() { registry->unlock(); }
        } unlock{self};

        for (uint32_t i = 0; i < max; ++i)
        {
            auto *e = entryAt(i);

            if (e->status.load(std::memory_order_acquire) != kActive)
                continue;
            if (e->topic_name_hash != name_hash)
                continue;
            if (e->role != static_cast<uint8_t>(role))
                continue;
            if (type_hash != 0 && e->type_hash != type_hash)
                continue;
            if (topic != e->topic_name) // hash-collision guard
                continue;

            results.push_back(readEntry(*e, machine(), domain_id_));
        }

        return results;
    }

    MachineId ShmRegistry::machine() const
    {
        return MachineId{header()->machine_id};
    }

    std::map<int32_t, RegistryEntry> ShmRegistry::snapshot()
    {
        std::map<int32_t, RegistryEntry> entries;

        lock();
        const uint32_t max = header()->max_entries;
        for (uint32_t i = 0; i < max; ++i)
        {
            auto *e = entryAt(i);
            if (e->status.load(std::memory_order_acquire) != kActive)
                continue;
            entries.emplace(static_cast<int32_t>(i), RegistryEntry{readEntry(*e, machine(), domain_id_), e->revision});
        }
        unlock();

        return entries;
    }

    uint64_t ShmRegistry::generation() const
    {
        return header()->generation.load(std::memory_order_acquire);
    }

    bool ShmRegistry::waitForChange(
        uint64_t known_generation,
        std::chrono::milliseconds timeout) const
    {
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + timeout;
        auto *hdr = const_cast<ShmRegistryHeader *>(header());

        // Sleep in the kernel until a writer notifies us (see RegistryNotify.hpp).
        // registryWait may return spuriously, so loop on the generation itself.
        for (;;)
        {
            if (hdr->generation.load(std::memory_order_acquire) != known_generation)
                return true;

            const auto remaining = deadline - steady_clock::now();
            if (remaining <= steady_clock::duration::zero())
                return false;

            detail::registryWait(hdr, domain_id_, known_generation,
                                 std::max(ceil<milliseconds>(remaining), milliseconds{1}));
        }
    }

    // ──── Maintenance ────

    size_t ShmRegistry::gcStaleEntries(std::chrono::seconds stale_timeout,
                                       std::chrono::seconds abandoned_timeout)
    {
        using std::chrono::nanoseconds;
        const uint64_t now = platform::steadyNowNs();
        const uint64_t stale_ns = static_cast<uint64_t>(nanoseconds{stale_timeout}.count());
        const uint64_t abandoned_ns = static_cast<uint64_t>(nanoseconds{abandoned_timeout}.count());

        // Pass 1 (locked, no syscalls): who has gone quiet?
        struct Suspect
        {
            uint32_t slot;
            platform::ProcessId owner;
            uint64_t heartbeat;
        };
        std::vector<Suspect> suspects;

        lock();
        const uint32_t max = header()->max_entries;
        for (uint32_t i = 0; i < max; ++i)
        {
            auto *e = entryAt(i);
            if (e->status.load(std::memory_order_relaxed) != kActive)
                continue;
            const uint64_t hb = e->heartbeat_ns.load(std::memory_order_relaxed);
            if (now > hb && now - hb > stale_ns)
                suspects.push_back({i, ownerOf(*e), hb});
        }
        unlock();

        if (suspects.empty())
            return 0;

        // Quiet is not dead: a process stopped in a debugger is quiet too.
        // Ask the OS, outside the lock, and keep only the entries that are
        // really unattended.  (A process whose ID has been given to another
        // one since counts as gone.)
        std::erase_if(suspects, [&](const Suspect &s)
                      { return now - s.heartbeat <= abandoned_ns && platform::processAlive(s.owner); });

        // Pass 2 (locked): reclaim, unless the owner showed up in between.
        size_t cleaned = 0;
        lock();
        for (const auto &s : suspects)
        {
            auto *e = entryAt(s.slot);
            if (e->status.load(std::memory_order_relaxed) == kActive && ownerOf(*e) == s.owner &&
                e->heartbeat_ns.load(std::memory_order_relaxed) == s.heartbeat)
            {
                e->status.store(kFree, std::memory_order_relaxed);
                ++cleaned;
            }
        }
        commit(cleaned > 0);
        return cleaned;
    }

} // namespace lux::communication::discovery
