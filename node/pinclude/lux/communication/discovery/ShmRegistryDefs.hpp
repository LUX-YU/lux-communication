#pragma once
/// Shared-memory layout of the discovery registry.
///
/// Everything in this file is mapped into several processes at once, so it is
/// plain fixed-size data.  ShmRegistry converts between these structs and
/// TopicEndpoint; nothing else in the library touches them.
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace lux::communication::discovery {

// ──────── Constants ────────

static constexpr uint32_t kShmRegistryMagic   = 0x4C555852; // "LUXR"

/// Bumped whenever the layout below changes.  It is part of the segment name
/// (see ShmRegistry::segmentName), so processes built against different
/// layouts never map the same registry.
static constexpr uint32_t kShmRegistryVersion = 9;

static constexpr size_t kMaxTopicNameLen = 240;
static constexpr size_t kMaxTypeNameLen  = 128;

enum class EntryStatus : uint32_t {
    Free   = 0,
    Active = 1,
};

/// Lock-free atomic types must be truly lock-free for cross-process safety.
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "atomic<uint32_t> must be lock-free for shared memory");
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "atomic<uint64_t> must be lock-free for shared memory");

/// One slot of the registry.  Fixed-size and cache-line-aligned.
struct alignas(64) TopicEndpointEntry {
    // ── Identity ──
    std::atomic<uint32_t> status;           // EntryStatus
    uint32_t              pid;              // the owner: platform::ProcessId { pid, process_start }
    uint64_t              process_start;
    uint64_t              topic_name_hash;  // FNV-1a, for fast filtering
    uint64_t              type_hash;

    // ── Names (null-terminated) ──
    char topic_name[kMaxTopicNameLen];
    char type_name[kMaxTypeNameLen];

    // ── Endpoint ──
    uint8_t  role;                          // discovery::Role
    uint8_t  networked;                     // TopicEndpoint::networked
    uint8_t  reserved[2];
    uint32_t revision;                      // bumped by ShmRegistry::touch()
    uint32_t endpoint_index;                // TopicEndpoint::id.index
    uint16_t net_port;                      // TopicEndpoint::net_port
    uint16_t reserved2;
    uint32_t node;                          // TopicEndpoint::node
    uint32_t reserved3;
    uint64_t encodings[4];                  // TopicEndpoint::encodings

    // ── Liveness ──
    std::atomic<uint64_t> heartbeat_ns;     // steady_clock timestamp
};

static_assert(sizeof(TopicEndpointEntry) % 64 == 0,
              "TopicEndpointEntry size must be a multiple of 64");

/// ShmRegistryHeader::attached once the last process has left and is about to
/// remove the segment's name: nobody joins a registry in this state.
static constexpr uint32_t kRegistryRetired = 0xFFFFFFFFu;

/// Header of the registry segment.  One cache line: the entries follow
/// directly, and they are aligned to one.
struct alignas(64) ShmRegistryHeader {
    std::atomic<uint32_t> magic;            // kShmRegistryMagic once initialised
    uint32_t              version;
    uint32_t              max_entries;
    std::atomic<uint32_t> change_seq;       // futex word for waitForChange (Linux)
    std::atomic<uint64_t> generation;       // incremented on every mutation
    std::atomic<uint32_t> spinlock;         // 0 = unlocked, 1 = locked
    std::atomic<uint32_t> attached;         // processes that have it mapped, or kRegistryRetired
    uint64_t              machine_id;       // discovery::MachineId, drawn by the creator
    uint8_t               reserved[24];
};

static_assert(sizeof(ShmRegistryHeader) == 64, "ShmRegistryHeader must be one cache line");
static_assert(sizeof(ShmRegistryHeader) % alignof(TopicEndpointEntry) == 0,
              "the entries behind the header must come out aligned");

} // namespace lux::communication::discovery
