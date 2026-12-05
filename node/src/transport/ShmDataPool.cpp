#include <lux/communication/transport/ShmDataPool.hpp>
#include <lux/communication/platform/Process.hpp>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <iterator>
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
          is_creator_(other.is_creator_),
          free_by_offset_(std::move(other.free_by_offset_)),
          free_by_size_(std::move(other.free_by_size_))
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
        // Nothing returned yet; the creator's index holds the whole capacity
        // as one free extent.
        header_->free_head.store(0, std::memory_order_release);
        free_by_offset_.clear();
        free_by_size_.clear();
        addFree(sizeof(PoolHeader), header_->capacity);
    }

    void ShmDataPool::eraseFree(std::map<uint64_t, uint64_t>::iterator it)
    {
        free_by_size_.erase({it->second, it->first});
        free_by_offset_.erase(it);
    }

    void ShmDataPool::addFree(uint64_t offset, uint64_t size)
    {
        auto next = free_by_offset_.lower_bound(offset);
        // A block that overlaps a free one is not ours to add (it would be
        // a second return of the same block): leave it out.
        if (next != free_by_offset_.end() && next->first < offset + size)
            return;
        if (next != free_by_offset_.begin())
        {
            auto prev = std::prev(next);
            if (prev->first + prev->second > offset)
                return;
            if (prev->first + prev->second == offset)
            {
                offset = prev->first;
                size += prev->second;
                eraseFree(prev);
            }
        }
        if (next != free_by_offset_.end() && offset + size == next->first)
        {
            size += next->second;
            eraseFree(next);
        }
        free_by_offset_.emplace(offset, size);
        free_by_size_.emplace(size, offset);
    }

    void ShmDataPool::takeReturned()
    {
        // All of the stack at once: what is pushed meanwhile waits for the
        // next time.  The links are written by the processes that pushed,
        // before their push (release); this exchange sees all of them.
        uint64_t cur = header_->free_head.exchange(0, std::memory_order_acq_rel);
        const uint64_t end = sizeof(PoolHeader) + header_->capacity;
        // However the links read, a walk ends: at most one block per
        // smallest possible block of the pool.
        uint64_t budget = header_->capacity / (sizeof(BlockHeader) + header_->min_block_size) + 1;
        while (cur != 0 && budget-- > 0)
        {
            // Written by other processes: checked before it is followed.
            if (cur < sizeof(PoolHeader) || cur + sizeof(BlockHeader) > end || cur % alignof(BlockHeader) != 0)
                break;
            const auto *block = reinterpret_cast<const BlockHeader *>(base_ + cur);
            const uint64_t next = block->next_free;
            const uint64_t size = block->total_size;
            if (size >= sizeof(BlockHeader) && size <= end - cur)
                addFree(cur, size);
            cur = next;
        }
    }

    ShmDataPool::AllocResult ShmDataPool::allocate(uint32_t size, uint32_t ref_count)
    {
        if (!is_creator_)
            return AllocResult{nullptr, 0};

        const uint64_t needed = (uint64_t{sizeof(BlockHeader)} + size + 15) / 16 * 16;
        if (needed > UINT32_MAX)
            return AllocResult{nullptr, 0};
        const uint64_t min_split = sizeof(BlockHeader) + header_->min_block_size;

        takeReturned();

        // The smallest free extent that fits.
        auto fit = free_by_size_.lower_bound({needed, 0});
        if (fit == free_by_size_.end())
            return AllocResult{nullptr, 0}; // no free block is large enough
        const uint64_t block_offset = fit->second;
        const uint64_t extent = fit->first;
        eraseFree(free_by_offset_.find(block_offset));

        // Its tail stays free if it is large enough to be a block.
        // (Split also when the whole extent would not fit the 32-bit size
        // in the block header.)
        uint64_t taken = extent;
        if (extent - needed >= min_split || extent > UINT32_MAX)
        {
            taken = needed;
            if (extent > needed)
                addFree(block_offset + needed, extent - needed);
        }

        auto *block = reinterpret_cast<BlockHeader *>(base_ + block_offset);
        block->pad0_ = 0;
        block->data_size = size;
        block->total_size = static_cast<uint32_t>(taken);
        block->next_free = 0;
        block->pad_ = 0;
        block->ref_count.store(ref_count, std::memory_order_release);

        header_->allocated_bytes.fetch_add(taken, std::memory_order_relaxed);

        // Payload starts right after BlockHeader.
        const uint64_t payload_offset = block_offset + sizeof(BlockHeader);
        return AllocResult{base_ + payload_offset, payload_offset};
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
            // The last reference: the block goes onto the returned stack, for
            // the creator to take into its free index.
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
