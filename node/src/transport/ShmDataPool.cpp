#include <lux/communication/transport/ShmDataPool.hpp>
#include <lux/communication/platform/Process.hpp>

#include <algorithm>
#include <new>
#include <utility>

namespace lux::communication::transport
{
    ShmResult<ShmDataPool> ShmDataPool::create(const std::string &shm_name, uint64_t capacity,
                                               uint32_t min_block, bool use_huge)
    {
        // Blocks are aligned like their header; open() checks that.
        min_block = std::max<uint32_t>(min_block, alignof(BlockHeader));
        min_block = (min_block + alignof(BlockHeader) - 1) / alignof(BlockHeader) * alignof(BlockHeader);
        if (capacity < sizeof(BlockHeader) + min_block)
            return shmFailure(ShmError::InvalidArgument);

        const size_t total = sizeof(PoolHeader) + capacity;
                const auto huge_opt = use_huge ? platform::HugePageOption::TryHuge
                                       : platform::HugePageOption::None;

        ShmDataPool pool;
        pool.shm_name_ = shm_name;
        pool.is_creator_ = true;

        if (!platform::SharedMemorySegment::roomFor(total))
            return shmFailure(ShmError::NoSpace);

        // As for a ring: the name is its creator's alone, so what is there
        // already is a leftover.
        platform::SharedMemorySegment::remove(shm_name);
        pool.shm_ = platform::SharedMemorySegment::open(shm_name, total, /*create=*/true, huge_opt);
        if (!pool.shm_)
            return shmFailure(ShmError::MapFailed);

        pool.base_ = static_cast<char *>(pool.shm_->data());
        pool.header_ = reinterpret_cast<PoolHeader *>(pool.base_);

        // Not ready until the magic is back (below).  It can be there already:
        // where an object lives as long as anybody has it open, this may be a
        // pool of this name that somebody still has mapped.
        pool.header_->magic.store(0, std::memory_order_seq_cst);
        pool.header_->version = kPoolVersion;
        pool.header_->capacity = capacity;
        pool.header_->min_block_size = min_block;
        pool.header_->pad0_ = 0;
        pool.header_->allocated_bytes.store(0, std::memory_order_relaxed);
        pool.initFreeList();

        // Magic last: open() must not accept a pool that is still being set up.
        pool.header_->magic.store(kPoolMagic, std::memory_order_release);
        return pool;
    }

    ShmResult<ShmDataPool> ShmDataPool::open(const std::string &shm_name)
    {
        
        ShmDataPool pool;
        pool.shm_name_ = shm_name;
        pool.is_creator_ = false;

        // All of it, in one step: its header says how large it is, and a
        // pool that is mapped stays, whatever its creator does next.  (A
        // look at the header first and a second open for the rest would
        // leave a moment in which the creator can remove it.)
        pool.shm_ = platform::SharedMemorySegment::openExisting(shm_name);
        if (!pool.shm_)
            return shmFailure(ShmError::NotFound);
        if (pool.shm_->size() < sizeof(PoolHeader))
            return shmFailure(ShmError::InvalidHeader);

        // The magic goes in last: a pool still being set up is not ready.
        const auto *hdr = static_cast<const PoolHeader *>(pool.shm_->data());
        if (hdr->magic.load(std::memory_order_acquire) != kPoolMagic || hdr->version != kPoolVersion)
            return shmFailure(ShmError::InvalidHeader);

        // The header is another process's word for how large the pool is;
        // what is mapped is what there is.  Blocks are found by that word.
        if (hdr->capacity > pool.shm_->size() - sizeof(PoolHeader))
            return shmFailure(ShmError::SizeMismatch);
        // Blocks are aligned and at least this large: a header that says
        // otherwise is not one of ours.
        if (hdr->min_block_size == 0 || hdr->min_block_size % alignof(BlockHeader) != 0)
            return shmFailure(ShmError::InvalidHeader);

        // A second look: a pool that was being set up again while its
        // header was read (see create()) is not ready either.
        if (hdr->magic.load(std::memory_order_acquire) != kPoolMagic) // as it is now
            return shmFailure(ShmError::InvalidHeader);

        pool.base_ = static_cast<char *>(pool.shm_->data());
        pool.header_ = reinterpret_cast<PoolHeader *>(pool.base_);
        return pool;
    }

    ShmDataPool::ShmDataPool(ShmDataPool &&other) noexcept
        : shm_(std::move(other.shm_)),
          header_(std::exchange(other.header_, nullptr)),
          base_(std::exchange(other.base_, nullptr)),
          shm_name_(std::move(other.shm_name_)),
          is_creator_(other.is_creator_)
    {
    }

    ShmDataPool &ShmDataPool::operator=(ShmDataPool &&other) noexcept
    {
        if (this != &other)
        {
            this->~ShmDataPool();
            new (this) ShmDataPool(std::move(other));
        }
        return *this;
    }

    ShmDataPool::~ShmDataPool()
    {
        if (shm_)
        {
            if (is_creator_)
                shm_->unlink();
            shm_.reset();
        }
    }

    void ShmDataPool::initFreeList()
    {
        // The entire capacity region starts as one big free block.
        const uint64_t block_offset = sizeof(PoolHeader);
        auto *block = reinterpret_cast<BlockHeader *>(base_ + block_offset);

        block->ref_count.store(0, std::memory_order_relaxed);
        block->data_size = 0;
        block->total_size = static_cast<uint32_t>(header_->capacity);
        block->next_free = 0; // 0 = end of list
        block->pad_ = 0;

        header_->free_head.store(block_offset, std::memory_order_release);
    }

    ShmDataPool::AllocResult ShmDataPool::allocate(uint32_t size, uint32_t ref_count)
    {
        const uint32_t needed = alignUp(
            static_cast<uint32_t>(sizeof(BlockHeader)) + size, 16);
        const uint32_t min_split = static_cast<uint32_t>(sizeof(BlockHeader)) + header_->min_block_size;

        // The free list has one consumer (this function, which the publisher
        // never runs concurrently with itself) and many producers: whichever
        // process drops the last reference to a block pushes it at the head
        // with a CAS.  Links between blocks already in the list are therefore
        // ours alone, but the head is not: it is only replaced with a CAS,
        // and if a release slipped in we walk the list again.
        for (;;)
        {
            bool raced = false;
            uint64_t prev_offset = 0; // 0 means head
            uint64_t cur_offset = header_->free_head.load(std::memory_order_acquire);

            while (cur_offset != 0)
            {
                auto *block = reinterpret_cast<BlockHeader *>(base_ + cur_offset);
                if (block->total_size < needed)
                {
                    prev_offset = cur_offset;
                    cur_offset = block->next_free;
                    continue;
                }

                // Found a fit.  Take the block out of the list; if it is big
                // enough, its tail stays in as a new free block.
                const uint32_t remainder = block->total_size - needed;
                const bool split = remainder >= min_split;
                uint64_t replacement = block->next_free;
                if (split)
                {
                    replacement = cur_offset + needed;
                    auto *tail = reinterpret_cast<BlockHeader *>(base_ + replacement);
                    tail->ref_count.store(0, std::memory_order_relaxed);
                    tail->data_size = 0;
                    tail->total_size = remainder;
                    tail->next_free = block->next_free;
                    tail->pad_ = 0;
                }

                if (prev_offset == 0)
                {
                    uint64_t expected = cur_offset;
                    if (!header_->free_head.compare_exchange_strong(
                            expected, replacement,
                            std::memory_order_release, std::memory_order_acquire))
                    {
                        raced = true; // nothing of the list was changed yet
                        break;
                    }
                }
                else
                {
                    reinterpret_cast<BlockHeader *>(base_ + prev_offset)->next_free = replacement;
                }

                if (split)
                    block->total_size = needed;

                block->ref_count.store(ref_count, std::memory_order_release);
                block->data_size = size;
                block->next_free = 0;

                header_->allocated_bytes.fetch_add(block->total_size, std::memory_order_relaxed);

                // Payload starts right after BlockHeader.
                char *payload = base_ + cur_offset + sizeof(BlockHeader);
                const uint64_t payload_offset = cur_offset + sizeof(BlockHeader);

                return AllocResult{payload, payload_offset};
            }

            if (!raced)
                return AllocResult{nullptr, 0}; // pool is full
        }
    }

    // Offsets arrive from other processes (in ring slots), so they are checked
    // against the segment before anything is read or written through them.

    const void *ShmDataPool::read(uint64_t pool_offset, uint32_t size) const
    {
        const uint64_t end = sizeof(PoolHeader) + header_->capacity;
        if (pool_offset < sizeof(PoolHeader) + sizeof(BlockHeader) ||
            pool_offset > end || size > end - pool_offset)
            return nullptr;
        return base_ + pool_offset;
    }

    BlockHeader *ShmDataPool::blockOf(uint64_t pool_offset)
    {
        const uint64_t end = sizeof(PoolHeader) + header_->capacity;
        if (pool_offset < sizeof(PoolHeader) + sizeof(BlockHeader) || pool_offset > end ||
            (pool_offset - sizeof(BlockHeader)) % alignof(BlockHeader) != 0)
            return nullptr;
        return reinterpret_cast<BlockHeader *>(base_ + pool_offset - sizeof(BlockHeader));
    }

    void ShmDataPool::retain(uint64_t pool_offset)
    {
        if (auto *block = blockOf(pool_offset))
            block->ref_count.fetch_add(1, std::memory_order_acq_rel);
    }

    void ShmDataPool::release(uint64_t pool_offset)
    {
        auto *block = blockOf(pool_offset);
        if (!block)
            return;

        if (block->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            // The last reference: the block goes back to the free list.
            header_->allocated_bytes.fetch_sub(block->total_size, std::memory_order_relaxed);
            returnToFreeList(pool_offset - sizeof(BlockHeader));
        }
    }

    void ShmDataPool::returnToFreeList(uint64_t block_offset)
    {
        auto *block = reinterpret_cast<BlockHeader *>(base_ + block_offset);
        block->data_size = 0;

        // CAS head-insert (multi-process safe).
        uint64_t old_head = header_->free_head.load(std::memory_order_acquire);
        do
        {
            block->next_free = old_head;
        } while (!header_->free_head.compare_exchange_weak(
            old_head, block_offset,
            std::memory_order_release, std::memory_order_acquire));
    }

    uint64_t ShmDataPool::capacity() const
    {
        return header_ ? header_->capacity : 0;
    }

    uint64_t ShmDataPool::allocatedBytes() const
    {
        return header_ ? header_->allocated_bytes.load(std::memory_order_relaxed) : 0;
    }

} // namespace lux::communication::transport
