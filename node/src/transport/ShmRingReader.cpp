#include <lux/communication/transport/ShmRingReader.hpp>
#include <lux/communication/platform/Process.hpp>

#include <algorithm>
#include <cassert>
#include <cstring>

namespace lux::communication::transport
{
    ShmResult<ShmRingReader> ShmRingReader::open(const std::string &shm_name)
    {
        
        ShmRingReader ring;
        ring.shm_name_ = shm_name;

        // How large the ring is, its header says: so all of it is mapped, in
        // one step.  (Mapping the header first and the whole ring afterwards
        // would be two opens, and a writer that is letting go of the ring
        // removes it between them — at the very moment its reader, having
        // seen the ring closed, looks for the one that replaces it.)
        ring.shm_ = platform::SharedMemorySegment::openExisting(shm_name);
        if (!ring.shm_)
            return shmFailure(ShmError::NotFound);
        if (ring.shm_->size() < sizeof(RingHeader))
            return shmFailure(ShmError::InvalidHeader);

        // The writer stores the magic last (release), so a ring that is still
        // being initialised is reported as not ready rather than read
        // half-built, and one that is ready is seen whole.
        auto *hdr = static_cast<RingHeader *>(ring.shm_->data());
        const uint32_t incarnation = hdr->writer.incarnation.load(std::memory_order_acquire);
        if (hdr->writer.magic.load(std::memory_order_acquire) != kRingMagic || hdr->writer.version != kRingVersion)
            return shmFailure(ShmError::InvalidHeader);

        ring.slot_count_ = hdr->writer.slot_count;
        ring.slot_size_ = hdr->writer.slot_size;

        // The header is another process's word for the ring's geometry.
        // Slots are found by it, so it must make sense — a power of two of
        // them, each with room past its header and 8-aligned for its atomic
        // state — and fit what is mapped.
        const uint32_t count = ring.slot_count_, size = ring.slot_size_;
        if (count == 0 || (count & (count - 1)) != 0 || size <= sizeof(SlotHeader) || size % 8 != 0)
            return shmFailure(ShmError::InvalidHeader);
        if (static_cast<uint64_t>(count) * size > ring.shm_->size() ||
            ring.shm_->size() < ringTotalSize(count, size))
            return shmFailure(ShmError::SizeMismatch);

        ring.header_ = hdr;
        ring.incarnation_ = incarnation;

        // A second look, now that everything has been read from the header.
        // Where an object lives as long as anybody has it open, a writer that
        // makes a ring of this name again finds the old one — which we may
        // have just mapped — and sets it up anew in place: it raises the
        // incarnation and takes the magic away first.  What was read
        // meanwhile is then of a ring that is not ready: the same answer as
        // for one being created.
        if (ring.header_->writer.magic.load(std::memory_order_acquire) != kRingMagic ||
            ring.header_->writer.incarnation.load(std::memory_order_acquire) != incarnation)
            return shmFailure(ShmError::InvalidHeader);

        return ring;
    }

    void ShmRingReader::advertiseWake(const std::string &channel_name)
    {
        auto &wake = header_->wake;
        if (channel_name.size() >= sizeof(wake.name))
            return; // does not fit: we poll
        std::memset(wake.name, 0, sizeof(wake.name));
        std::memcpy(wake.name, channel_name.data(), channel_name.size());
        wake.generation.fetch_add(1, std::memory_order_seq_cst);
    }

    bool ShmRingReader::writerWakes() const
    {
        const auto &wake = header_->wake;
        const uint32_t generation = wake.generation.load(std::memory_order_acquire);
        return generation != 0 && wake.name[0] != '\0' &&
               wake.refused.load(std::memory_order_acquire) != generation;
    }


ShmRingReader::~ShmRingReader()
    {
        if (shm_)
        {
            shm_.reset();
        }
    }

    ShmRingReader::ShmRingReader(ShmRingReader &&other) noexcept
        : shm_(std::move(other.shm_)), header_(other.header_), slot_count_(other.slot_count_), slot_size_(other.slot_size_), view_held_(other.view_held_), incarnation_(other.incarnation_), shm_name_(std::move(other.shm_name_))
    {
        other.header_ = nullptr;
        other.view_held_ = false;
    }

    ShmRingReader &ShmRingReader::operator=(ShmRingReader &&other) noexcept
    {
        if (this != &other)
        {
            shm_ = std::move(other.shm_);
            header_ = other.header_;
            slot_count_ = other.slot_count_;
            slot_size_ = other.slot_size_;
            view_held_ = other.view_held_;
            incarnation_ = other.incarnation_;
            shm_name_ = std::move(other.shm_name_);

            other.header_ = nullptr;
            other.view_held_ = false;
        }
        return *this;
    }

    ShmRingReader::ReadView
    ShmRingReader::acquireReadView()
    {
        // One view at a time.  Acquiring again without releasing would hand
        // out the same slot twice, so it is refused — loudly in debug builds,
        // because the empty result is otherwise indistinguishable from "no data".
        assert(!view_held_ && "ShmRingReader: previous ReadView must be released before acquiring another");
        if (view_held_)
            return {};

        // Made again under its name in this object (see RingWriterLine::
        // incarnation): not ours to read any more; closed() says so.
        if (header_->writer.incarnation.load(std::memory_order_relaxed) != incarnation_) [[unlikely]]
            return {};

        const uint64_t rseq = header_->reader.read_seq.load(std::memory_order_relaxed);

        if (header_->writer.write_seq.load(std::memory_order_acquire) <= rseq)
            return {}; // nothing there

        const uint32_t idx = static_cast<uint32_t>(rseq & (slot_count_ - 1));
        auto *slot = static_cast<SlotHeader *>(
            const_cast<void *>(slotAt(header_, idx, slot_size_)));

        // The writer marks the slot Ready before it advances write_seq, so it
        // is Ready now — unless the other process left it in some state it
        // never should (it crashed half-way): then nothing is read.
        if (slot->state.load(std::memory_order_acquire) != static_cast<uint32_t>(SlotState::Ready)) [[unlikely]]
            return {};

        slot->state.store(static_cast<uint32_t>(SlotState::Reading),
                          std::memory_order_relaxed);
        view_held_ = true;

        // The size comes from the other process: never hand out more than a slot holds.
        return ReadView{this, slotPayload(slot),
                        std::min(slot->payload_size, maxSlotPayload(slot_size_))};
    }

    void ShmRingReader::releaseView()
    {
        if (!view_held_ || !header_)
            return;
        if (header_->writer.incarnation.load(std::memory_order_acquire) != incarnation_) [[unlikely]]
        {
            // Set up anew while we read: its slots and positions are the new
            // ring's, and ours to leave alone.
            view_held_ = false;
            return;
        }

        const uint64_t rseq = header_->reader.read_seq.load(std::memory_order_relaxed);
        const uint32_t idx = static_cast<uint32_t>(rseq & (slot_count_ - 1));
        auto *slot = static_cast<SlotHeader *>(
            const_cast<void *>(slotAt(header_, idx, slot_size_)));

        // Release: the writer may now reuse this slot.
        slot->state.store(static_cast<uint32_t>(SlotState::Free),
                          std::memory_order_release);
        header_->reader.read_seq.store(rseq + 1, std::memory_order_release);

        view_held_ = false;
    }

    bool ShmRingReader::closed() const
    {
        // Closed by its writer, or replaced in this very object by a ring
        // made again under its name: either way this one is over.
        return header_->writer.closed.load(std::memory_order_acquire) != 0 ||
               header_->writer.incarnation.load(std::memory_order_acquire) != incarnation_;
    }

} // namespace lux::communication::transport
