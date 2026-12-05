#pragma once

/// ShmDataPool — shared-memory data pool for large message 1:N transmission.
///
/// The pool is a single SHM segment with a variable-size allocator.
/// Publisher allocates a block (one reference, its own), serialises data
/// once, and writes a PoolDescriptor into the ring of each receiving node,
/// taking a reference for each.  Each of those reads from the pool and gives
/// its reference back; the last one pushes the block onto the pool's stack of
/// returned blocks (in the shared memory: whichever process it is).
///
/// Only the publisher allocates, so what is free is known to it alone: an
/// index in its own memory, by offset and by size.  Before allocating it
/// takes the returned blocks into the index, merging each with the free
/// blocks next to it, and then takes the smallest free block that fits.  A
/// pool used for messages of varying size therefore does not fall apart into
/// pieces too small for the larger ones.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/visibility.h>
#include <lux/communication/ShmError.hpp>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>

namespace lux::communication::transport
{
    // ──── Constants ────

    static constexpr uint32_t kPoolMagic = 0x4C555850; // "LUXP"
    static constexpr uint32_t kPoolVersion = 2;

    /// Messages larger than this threshold (serialised size) use the data pool path
    /// when there are multiple subscribers.
    static constexpr uint32_t kPoolThreshold = 64 * 1024; // 64 KB

    // ──── Structures ────

    struct alignas(64) PoolHeader
    {
        /// kPoolMagic once set up: stored last (release), loaded first (acquire).
        std::atomic<uint32_t> magic;
        uint32_t version;
        uint64_t capacity; // usable bytes (excluding PoolHeader)
        uint32_t min_block_size;
        uint32_t pad0_;
        std::atomic<uint64_t> free_head; // returned blocks, a stack: offset of the last returned (0 = none)
        std::atomic<uint64_t> allocated_bytes;
        char pad_[24];
    };
    static_assert(sizeof(PoolHeader) == 64);

    struct alignas(16) BlockHeader
    {
        uint32_t pad0_;
        std::atomic<uint32_t> ref_count; ///< references held: the publisher's while it hands the block out, one per reader
        uint32_t data_size;  // actual payload bytes
        uint32_t total_size; // sizeof(BlockHeader) + payload_capacity (aligned)
        uint64_t next_free;  // offset of the block returned before it (on the returned stack)
        uint64_t pad_;
    };
    static_assert(sizeof(BlockHeader) == 32);

    /// Descriptor stored in a ring slot when the actual data resides in ShmDataPool.
    struct PoolDescriptor
    {
        uint64_t pool_offset; ///< Byte offset of payload from pool SHM base (its BlockHeader is just before)
        uint32_t data_size;   ///< Serialised payload size
        uint32_t reserved = 0;
    };

    static_assert(sizeof(PoolDescriptor) == 16);

    // ──── ShmDataPool class ────

    class LUX_COMMUNICATION_PUBLIC ShmDataPool
    {
    public:
        /// Create a new pool (Publisher side).
        /// @param shm_name   Logical SHM name (platform-adjusted internally).
        /// @param capacity   Total pool capacity in bytes (excluding PoolHeader).
        /// @param min_block  Minimum block size (alignment granularity).
        /// @param use_huge   Request huge pages (graceful fallback if unavailable).
        /// @return The pool, or InvalidArgument (capacity below one block), MapFailed.
        [[nodiscard]] static ShmResult<ShmDataPool> create(
            const std::string &shm_name, uint64_t capacity,
            uint32_t min_block = 4096, bool use_huge = false);

        /// Open an existing pool (Subscriber side).
        /// @param shm_name  Logical SHM name (must match publisher's).
        /// @return The pool, or NotFound (not yet, or not any more), InvalidHeader
        ///         (still being created, or not a pool), SizeMismatch (its header
        ///         describes more than the segment holds).
        [[nodiscard]] static ShmResult<ShmDataPool> open(const std::string &shm_name);

        ~ShmDataPool();

        ShmDataPool(const ShmDataPool &) = delete;
        ShmDataPool &operator=(const ShmDataPool &) = delete;
        ShmDataPool(ShmDataPool &&other) noexcept;
        ShmDataPool &operator=(ShmDataPool &&other) noexcept;

        // ──── Publisher API ────

        struct AllocResult
        {
            void *payload;        ///< Writable pointer to block payload area
            uint64_t pool_offset; ///< Offset of payload from SHM base: what names the block
        };

        /// Allocate a block of at least @p size bytes. ref_count is set to @p ref_count.
        /// The creator only; must not run concurrently with itself; releases
        /// may run at any time.
        /// @return result with payload==nullptr if no free block is large enough.
        AllocResult allocate(uint32_t size, uint32_t ref_count);

        /// Add one reference to the block whose payload is at @p pool_offset:
        /// one for every reader it is handed to.
        void retain(uint64_t pool_offset);

        // ──── Subscriber API ────
        //
        // The offsets below come out of ring slots, i.e. from another process.
        // One that cannot belong to this pool is refused rather than followed.

        /// Get a read-only pointer to @p size payload bytes at @p pool_offset,
        /// or nullptr if that range is not inside the pool.
        const void *read(uint64_t pool_offset, uint32_t size) const;

        /// Drop one reference to the block whose payload is at @p pool_offset;
        /// the last one returns it to the free list.
        void release(uint64_t pool_offset);

        // ──── Info ────

        uint64_t capacity() const;
        uint64_t allocatedBytes() const;
        const std::string &shmName() const { return shm_name_; }

    private:
        ShmDataPool() = default; // use create() / open()

        void initFreeList();
        void returnToFreeList(uint64_t block_offset);

        /// Take the returned blocks into the free index (creator only).
        void takeReturned();
        /// Put a free extent into the index, merged with free neighbours.
        void addFree(uint64_t offset, uint64_t size);
        void eraseFree(std::map<uint64_t, uint64_t>::iterator it);

        /// The header of the block whose payload is at @p pool_offset, or
        /// nullptr if no block can be there (the offset came from another process).
        BlockHeader *blockOf(uint64_t pool_offset);

        /// Align size up to 16-byte boundary.
        static uint32_t alignUp(uint32_t size, uint32_t alignment)
        {
            return (size + alignment - 1) & ~(alignment - 1);
        }

        std::unique_ptr<platform::SharedMemorySegment> shm_;
        PoolHeader *header_ = nullptr;
        char *base_ = nullptr; // == shm_->data()
        std::string shm_name_;
        bool is_creator_ = false;

        // The creator's index of free extents (block offset → bytes, and
        // (bytes, offset) for the smallest fit).  Blocks handed out or on the
        // returned stack are in neither.
        std::map<uint64_t, uint64_t>                 free_by_offset_;
        std::set<std::pair<uint64_t, uint64_t>>      free_by_size_;
    };

} // namespace lux::communication::transport
