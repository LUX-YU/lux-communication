#pragma once
#include <atomic>
#include <cstdint>
#include <cstddef>

namespace lux::communication::transport
{
    static constexpr uint32_t kRingMagic = 0x4C555851; // "LUXQ" (the registry's is "LUXR")
    static constexpr uint32_t kRingVersion = 6;

    // ──── Cache-line-aligned header sections ────

    /// Writer-owned cache line (cache line 0).
    struct alignas(64) RingWriterLine
    {
        /// kRingMagic once the ring is set up: stored last (release), loaded
        /// first (acquire), so a reader that sees it sees the rest.
        std::atomic<uint32_t> magic{0};
        uint32_t version = 0;
        uint32_t slot_count = 0;            // a power of 2
        uint32_t slot_size = 0;             // bytes per slot (including SlotHeader); a multiple of 8
        std::atomic<uint64_t> write_seq{0}; // next sequence to write
        std::atomic<uint32_t> closed{0};    // set by the writer when it lets go of the ring
        /// Counts the rings made under this name in this object.  Where a name
        /// finds an object still held open elsewhere (Windows), a ring made
        /// again is that object set up anew; the writer and reader of the
        /// earlier one tell by this that it is no longer theirs.
        std::atomic<uint32_t> incarnation{0};
    };
    static_assert(sizeof(RingWriterLine) == 64);

    /// Reader-owned cache line (cache line 1).
    struct alignas(64) RingReaderLine
    {
        std::atomic<uint64_t> read_seq{0}; // next sequence to read
        /// Whose the messages left in the ring are — one of the values
        /// below.  Reader and writer change it by compare-and-swap only, so
        /// that exactly one of them gives back what a message refers to
        /// (blocks of the data pool):
        ///
        ///   Present    the reader's: it reads (or has not come yet)
        ///   Gone       the reader reads no more (it unsubscribed).  It may
        ///              come back — its node subscribes again — and make it
        ///              Present, unless the writer was first:
        ///   TakenBack  the writer's, for good: it gives back what is left,
        ///              and a reader that comes now finds the ring over
        std::atomic<uint32_t> gone{0};
    };
    inline constexpr uint32_t kReaderPresent   = 0;
    inline constexpr uint32_t kReaderGone      = 1;
    inline constexpr uint32_t kReaderTakenBack = 2;
    static_assert(sizeof(RingReaderLine) == 64);

    /// Cache line 2: how to wake a reader that reads several rings on one
    /// thread and sleeps on a channel of its own (see ShmWake.hpp).
    struct alignas(64) RingWakeLine
    {
        std::atomic<uint32_t> generation{0}; // bumped by the reader once `name` is in place
        std::atomic<uint32_t> refused{0};    // the generation whose channel the writer could not open
        char name[56] = {};                  // the reader's wake channel; empty = it polls
    };
    static_assert(sizeof(RingWakeLine) == 64);

    /// The full ring header occupying the first 192 bytes of SHM.
    struct RingHeader
    {
        RingWriterLine writer; // offset 0x00
        RingReaderLine reader; // offset 0x40
        RingWakeLine wake;     // offset 0x80
    };
    static_assert(sizeof(RingHeader) == 192);

    static_assert(alignof(RingHeader) == 64);

    // ──── Per-slot header ────

    /// A slot is Ready from its commit until the reader takes it (Reading),
    /// and Free once the reader is done.  The writer tells by it which unread
    /// slots are still the ring's to give back (forEachUnread()).
    enum class SlotState : uint32_t
    {
        Free = 0,
        Ready = 2,
        Reading = 3,
    };

    struct SlotHeader
    {
        std::atomic<uint32_t> state{0}; // SlotState
        uint32_t payload_size = 0;      // FrameHeader + serialized data
        uint64_t pad_ = 0;              // the payload starts 16-byte aligned
    };
    static_assert(sizeof(SlotHeader) == 16);

    // ──── Helper functions ────

    /// Total SHM bytes needed for a ring with the given parameters.
    inline size_t ringTotalSize(uint32_t slot_count, uint32_t slot_size)
    {
        return sizeof(RingHeader) + static_cast<size_t>(slot_count) * static_cast<size_t>(slot_size);
    }

    /// Pointer to slot[index] (SlotHeader + payload area).
    inline void *slotAt(void *base, uint32_t index, uint32_t slot_size)
    {
        return static_cast<char *>(base) + sizeof(RingHeader) + static_cast<size_t>(index) * slot_size;
    }
    inline const void *slotAt(const void *base, uint32_t index, uint32_t slot_size)
    {
        return static_cast<const char *>(base) + sizeof(RingHeader) + static_cast<size_t>(index) * slot_size;
    }

    /// Pointer to the payload region inside a slot (skip SlotHeader).
    inline void *slotPayload(void *slot)
    {
        return static_cast<char *>(slot) + sizeof(SlotHeader);
    }
    inline const void *slotPayload(const void *slot)
    {
        return static_cast<const char *>(slot) + sizeof(SlotHeader);
    }

    /// Maximum payload bytes that fit in one slot.
    inline uint32_t maxSlotPayload(uint32_t slot_size)
    {
        return slot_size - static_cast<uint32_t>(sizeof(SlotHeader));
    }

    /// Check that slot_count is a power of two.
    inline bool isPowerOf2(uint32_t n)
    {
        return n != 0 && (n & (n - 1)) == 0;
    }

} // namespace lux::communication::transport
