#pragma once
/// Names of the shared-memory objects a publisher creates.
///
/// They are pure functions of facts both sides already know from discovery
/// (domain, topic, who the publisher is, which node the subscribers are in,
/// the encoding), so a subscriber derives the name of its ring instead of
/// being told it.  That matters because a ring exists per (publisher,
/// receiving node, encoding) while a publisher has one discovery record: the
/// record has no room for a name per receiver.
///
/// A publisher is identified by its process plus its TopicEndpoint::id, a
/// receiver by its process ID plus its node's index, so several publishers
/// of one topic inside one process, and several nodes, each get objects of
/// their own.
///
/// Every name ends in who made the object: when that process started, and the
/// PID namespace it is in ("_o<start>.<namespace>", both in hex).  A process
/// ID alone names a process only for as long as it runs, and only among the
/// processes that count them the same way: with these two, whoever clears
/// away what a crash left (ShmReclaim.hpp) can tell a dead creator from one
/// whose ID has been given out again, and leaves alone what processes of
/// another PID namespace made — containers that share /dev/shm, whose
/// processes it cannot see.  (Their names differ, so they do not find each
/// other's objects either: to this library they are different machines.)
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

#include <lux/communication/platform/Process.hpp>

namespace lux::communication::transport
{
    /// What every name below starts with.
    inline constexpr const char *kShmNamePrefix = "lux_";

    /// The SPSC ring carrying @p topic_hash from publisher (@p pub, @p pub_id)
    /// to the subscribers of node @p sub_node in process @p sub_pid that take
    /// @p encoding (a codec::EncodingId value).
    inline std::string shmRingName(uint64_t domain_id, uint64_t topic_hash,
                                   const platform::ProcessId &pub, uint32_t pub_id,
                                   uint32_t sub_pid, uint32_t sub_node, uint64_t encoding,
                                   uint64_t pid_namespace = platform::pidNamespace())
    {
        char buf[224];
        std::snprintf(buf, sizeof(buf), "lux_ring_%llu_%016llx_%u.%u_%u.n%u_%016llx_o%llx.%llx",
                      static_cast<unsigned long long>(domain_id),
                      static_cast<unsigned long long>(topic_hash),
                      pub.pid, pub_id, sub_pid, sub_node,
                      static_cast<unsigned long long>(encoding),
                      static_cast<unsigned long long>(pub.start),
                      static_cast<unsigned long long>(pid_namespace));
        return buf;
    }

    /// The large-message pool publisher (@p pub, @p pub_id) shares with all
    /// its subscribers.
    inline std::string shmPoolName(uint64_t domain_id, uint64_t topic_hash,
                                   const platform::ProcessId &pub, uint32_t pub_id,
                                   uint64_t pid_namespace = platform::pidNamespace())
    {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "lux_pool_%llu_%016llx_%u.%u_o%llx.%llx",
                      static_cast<unsigned long long>(domain_id),
                      static_cast<unsigned long long>(topic_hash),
                      pub.pid, pub_id,
                      static_cast<unsigned long long>(pub.start),
                      static_cast<unsigned long long>(pid_namespace));
        return buf;
    }

    /// The page a node's IO thread sleeps on, the @p index-th one process
    /// @p owner made.
    inline std::string shmWakeName(const platform::ProcessId &owner, uint32_t index,
                                   uint64_t pid_namespace = platform::pidNamespace())
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "lux_wake_%u_%u_o%llx.%llx", owner.pid, index,
                      static_cast<unsigned long long>(owner.start),
                      static_cast<unsigned long long>(pid_namespace));
        return buf;
    }

    /// Whether @p name is one shmWakeName() makes: what a ring writer checks
    /// before it opens the channel a reader named (and, on Linux, the socket
    /// next to it, which is a path).
    inline bool isShmWakeName(const std::string &name)
    {
        unsigned pid = 0, id = 0;
        unsigned long long start = 0, ns = 0;
        int end = 0;
        return std::sscanf(name.c_str(), "lux_wake_%u_%u_o%llx.%llx%n", &pid, &id, &start, &ns, &end) == 4 &&
               static_cast<size_t>(end) == name.size();
    }

    /// Linux: the socket a wake page comes with (see ShmWake.hpp), in the same
    /// directory as shared memory, so that it is reclaimed with it.
    inline std::string shmWakeSocketName(const std::string &wake_name) { return wake_name + "_sock"; }

    /// Who made a shared-memory object: read back from its name.
    struct ShmOwner
    {
        platform::ProcessId process;
        uint64_t pid_namespace = 0; ///< as platform::pidNamespace() gave it to the creator

        bool operator==(const ShmOwner &) const = default;
    };

    /// The process that created the object called @p name, when it is one of
    /// the above: the publisher for a ring or a pool, the node's process for
    /// a wake page.  Nothing for any other name — the discovery registry
    /// among them, which belongs to no single process.
    inline std::optional<ShmOwner> shmOwner(const std::string &name)
    {
        unsigned long long domain = 0, topic = 0, encoding = 0, start = 0, ns = 0;
        unsigned pid = 0, id = 0, peer_pid = 0, peer_node = 0;
        int end = 0;
        const auto whole = [&] { return static_cast<size_t>(end) == name.size(); };
        const auto owner = [&] { return ShmOwner{platform::ProcessId{pid, start}, ns}; };

        // %n says how far a pattern got, so a name that merely begins like
        // one of ours is not taken for it.
        if (std::sscanf(name.c_str(), "lux_ring_%llu_%16llx_%u.%u_%u.n%u_%16llx_o%llx.%llx%n",
                        &domain, &topic, &pid, &id, &peer_pid, &peer_node, &encoding, &start, &ns, &end) == 9 &&
            whole())
            return owner();
        if (std::sscanf(name.c_str(), "lux_pool_%llu_%16llx_%u.%u_o%llx.%llx%n",
                        &domain, &topic, &pid, &id, &start, &ns, &end) == 6 &&
            whole())
            return owner();
        if (std::sscanf(name.c_str(), "lux_wake_%u_%u_o%llx.%llx%n", &pid, &id, &start, &ns, &end) == 4 && whole())
            return owner();
        if (std::sscanf(name.c_str(), "lux_wake_%u_%u_o%llx.%llx_sock%n", &pid, &id, &start, &ns, &end) == 4 && whole())
            return owner();
        return std::nullopt;
    }

} // namespace lux::communication::transport
