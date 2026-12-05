#include <lux/communication/transport/ShmRingWriter.hpp>
#include <lux/communication/platform/Process.hpp>

#include <cstring>

namespace lux::communication::transport
{
    ShmResult<ShmRingWriter> ShmRingWriter::create(
        const std::string &shm_name, uint32_t slot_count, uint32_t slot_size)
    {
        // Slots hold atomics: 8-aligned, each of them.
        if (!isPowerOf2(slot_count) || slot_size <= sizeof(SlotHeader) || slot_size % 8 != 0)
            return shmFailure(ShmError::InvalidArgument);

        const size_t total = ringTotalSize(slot_count, slot_size);
        
        ShmRingWriter ring;
        ring.slot_count_ = slot_count;
        ring.slot_size_ = slot_size;
        ring.shm_name_ = shm_name;

        if (!platform::SharedMemorySegment::roomFor(total))
            return shmFailure(ShmError::NoSpace);

        // The name is this publisher's alone.  An object already there was
        // left by a dead process that had our PID, perhaps with another
        // geometry: it is removed, not inherited.
        platform::SharedMemorySegment::remove(shm_name);
        ring.shm_ = platform::SharedMemorySegment::open(shm_name, total, /*create=*/true);
        if (!ring.shm_)
            return shmFailure(ShmError::MapFailed);

        auto *hdr = ring.header_ = static_cast<RingHeader *>(ring.shm_->data());

        // Where the name found an object still held open (Windows: it lives
        // as long as anyone has it), this is that object, set up anew.  Its
        // incarnation goes up first: the writer and the reader of the ring
        // it held stop touching it as soon as they look.
        auto &w = hdr->writer;
        ring.incarnation_ = ring.shm_->wasCreated() ? 1 : w.incarnation.load(std::memory_order_acquire) + 1;
        w.incarnation.store(ring.incarnation_, std::memory_order_seq_cst);

        // The magic goes in last (below): a reader that opens the ring
        // mid-initialisation sees it as not ready rather than read
        // half-initialised slots.
        w.magic.store(0, std::memory_order_seq_cst);
        w.version = kRingVersion;
        w.slot_count = slot_count;
        w.slot_size = slot_size;
        w.write_seq.store(0, std::memory_order_relaxed);
        w.closed.store(0, std::memory_order_relaxed);

        // Initialise reader cacheline
        auto &r = hdr->reader;
        r.read_seq.store(0, std::memory_order_relaxed);
        r.gone.store(kReaderPresent, std::memory_order_relaxed); // (an object set up anew had a reader before)

        // Initialise the wake line: no reader has said how to wake it yet.
        hdr->wake.generation.store(0, std::memory_order_relaxed);
        hdr->wake.refused.store(0, std::memory_order_relaxed);
        std::memset(hdr->wake.name, 0, sizeof(hdr->wake.name));

        // Zero all slots
        for (uint32_t i = 0; i < slot_count; ++i)
        {
            auto *slot = static_cast<SlotHeader *>(slotAt(hdr, i, slot_size));
            slot->state.store(static_cast<uint32_t>(SlotState::Free),
                              std::memory_order_relaxed);
            slot->payload_size = 0;
            slot->pad_ = 0;
        }

        w.magic.store(kRingMagic, std::memory_order_release); // ready for readers
        return ring;
    }

    ShmRingWriter::~ShmRingWriter()
    {
        close();
    }

    void ShmRingWriter::close()
    {
        if (!shm_)
            return;

        // Tell the reader nothing more will come through this ring.  A new
        // ring of the same name may follow (the publisher reconnecting);
        // the flag is how a reader still attached to this one finds out.
        // Unless the new one is here already, in this very object: then the
        // flag is its business, not ours (its reader learns of the change
        // from the incarnation).
        if (!superseded())
        {
            header_->writer.closed.store(1, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            wakeReader();
        }
        wake_.reset();

        shm_->unlink(); // only while the name is still this ring's
        shm_.reset();
        header_ = nullptr;
    }

    ShmRingWriter::ShmRingWriter(ShmRingWriter &&other) noexcept
        : shm_(std::move(other.shm_)), header_(other.header_), slot_count_(other.slot_count_), slot_size_(other.slot_size_), cached_read_seq_(other.cached_read_seq_), shm_name_(std::move(other.shm_name_)), incarnation_(other.incarnation_), wake_(std::move(other.wake_)), wake_generation_(other.wake_generation_)
    {
        other.header_ = nullptr;
    }

    ShmRingWriter &ShmRingWriter::operator=(ShmRingWriter &&other) noexcept
    {
        if (this != &other)
        {
            close();

            shm_ = std::move(other.shm_);
            header_ = other.header_;
            slot_count_ = other.slot_count_;
            slot_size_ = other.slot_size_;
            cached_read_seq_ = other.cached_read_seq_;
            shm_name_ = std::move(other.shm_name_);
            incarnation_ = other.incarnation_;
            wake_ = std::move(other.wake_);
            wake_generation_ = other.wake_generation_;
            other.header_ = nullptr;
        }
        return *this;
    }

    void *ShmRingWriter::acquireSlot()
    {
        if (superseded()) [[unlikely]]
            return nullptr; // the ring is somebody else's now: nothing more of ours goes in

        const uint64_t wseq = header_->writer.write_seq.load(std::memory_order_relaxed);

        // Check if ring is full (using cached read_seq first to avoid cross-process load).
        if (wseq - cached_read_seq_ >= slot_count_)
        {
            // Refresh from shared memory.
            cached_read_seq_ = header_->reader.read_seq.load(std::memory_order_acquire);
            if (wseq - cached_read_seq_ >= slot_count_)
                return nullptr; // ring genuinely full
        }

        const uint32_t idx = static_cast<uint32_t>(wseq & (slot_count_ - 1));
        auto *slot = static_cast<SlotHeader *>(slotAt(header_, idx, slot_size_));

        // Nothing to mark: a slot is no reader's until write_seq passes it.
        return slotPayload(slot);
    }

    void ShmRingWriter::commitSlot(uint32_t payload_size)
    {
        const uint64_t wseq = header_->writer.write_seq.load(std::memory_order_relaxed);
        const uint32_t idx = static_cast<uint32_t>(wseq & (slot_count_ - 1));
        auto *slot = static_cast<SlotHeader *>(slotAt(header_, idx, slot_size_));

        slot->payload_size = payload_size;
        // Release: ensure payload bytes are visible before state becomes Ready.
        slot->state.store(static_cast<uint32_t>(SlotState::Ready),
                          std::memory_order_release);

        // Advance write_seq: after the slot (release), and before we look
        // whether the reader is about to sleep (see ShmWake.hpp) — either we
        // see that below, or its look at write_seq after its fence sees this.
        // A seq_cst store does that without a separate full barrier.
        header_->writer.write_seq.store(wseq + 1, std::memory_order_seq_cst);
        wakeReader();
    }

    void ShmRingWriter::wakeReader()
    {
        // A reader that sleeps on a channel of its own, shared by all the
        // rings it reads.  It leaves the name in the ring when it opens it.
        auto &wake = header_->wake;
        const uint32_t generation = wake.generation.load(std::memory_order_seq_cst);
        if (generation != wake_generation_) [[unlikely]]
        {
            wake_generation_ = generation;
            char name[sizeof(wake.name) + 1] = {};
            std::memcpy(name, wake.name, sizeof(wake.name));
            wake_ = ShmWakeSender::open(name);
            if (!wake_ && name[0] != '\0')
                wake.refused.store(generation, std::memory_order_release); // it will have to poll
        }
        if (wake_)
            wake_->wakeIfSleeping();
    }


    void ShmRingWriter::forEachUnread(const std::function<void(const void *payload, uint32_t size)> &fn) const
    {
        if (!header_)
            return;
        const uint64_t wseq = header_->writer.write_seq.load(std::memory_order_relaxed);
        const uint64_t rseq = header_->reader.read_seq.load(std::memory_order_acquire);
        // A reader that died with the ring in some impossible state is
        // trusted no further than the ring is long.
        if (wseq - rseq > slot_count_)
            return;
        for (uint64_t seq = rseq; seq != wseq; ++seq)
        {
            auto *slot = static_cast<const SlotHeader *>(
                slotAt(header_, static_cast<uint32_t>(seq & (slot_count_ - 1)), slot_size_));
            if (slot->state.load(std::memory_order_acquire) != static_cast<uint32_t>(SlotState::Ready))
                continue; // the one the reader had taken: whatever it held is the reader's
            if (slot->payload_size > transport::maxSlotPayload(slot_size_))
                continue;
            fn(slotPayload(slot), slot->payload_size);
        }
    }

    uint32_t ShmRingWriter::maxPayloadSize() const
    {
        return transport::maxSlotPayload(slot_size_);
    }

} // namespace lux::communication::transport
