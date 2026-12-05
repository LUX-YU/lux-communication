#pragma once
#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/transport/ShmRingBuffer.hpp>
#include <lux/communication/transport/ShmWake.hpp>
#include <lux/communication/visibility.h>
#include <lux/communication/ShmError.hpp>
#include <functional>
#include <memory>
#include <string>

namespace lux::communication::transport
{
    /// SPSC ring-buffer writer — the Publisher side.
    ///
    /// Creates a new shared-memory segment, initialises the RingHeader, and
    /// provides the SPSC write protocol (acquire → memcpy → commit → notify).
    class LUX_COMMUNICATION_PUBLIC ShmRingWriter
    {
    public:
        /// Create a new SHM ring.
        /// @param shm_name    Logical name (will be platform-adjusted internally).
        /// @param slot_count  Number of slots (must be a power of 2).
        /// @param slot_size   Bytes per slot including SlotHeader (>= 4 KB recommended).
        /// @return The ring, or InvalidArgument (geometry), MapFailed.
        [[nodiscard]] static ShmResult<ShmRingWriter> create(
            const std::string &shm_name,
            uint32_t slot_count = 16,
            uint32_t slot_size = 1024 * 1024);

        ~ShmRingWriter();

        ShmRingWriter(const ShmRingWriter &) = delete;
        ShmRingWriter &operator=(const ShmRingWriter &) = delete;
        ShmRingWriter(ShmRingWriter &&other) noexcept;
        ShmRingWriter &operator=(ShmRingWriter &&other) noexcept;

        /// Acquire the next writable slot's **payload** area.
        /// @return Pointer past the SlotHeader, or nullptr if ring is full.
        void *acquireSlot();

        /// Commit the current slot: mark it READY, advance write_seq, wake reader.
        /// @param payload_size  Actual bytes written into the payload area.
        /// (A slot acquired and not committed is simply not committed: the
        /// next acquireSlot() gives it again.)
        void commitSlot(uint32_t payload_size);

        /// For a ring whose reader is gone for good (its process ended, or
        /// takeBack() said so): @p fn on each message it never took —
        /// committed, and still marked Ready — with the payload and its
        /// size.  The slot the reader was in the middle of is not among
        /// them.  Not while a reader may still read.
        void forEachUnread(const std::function<void(const void *payload, uint32_t size)> &fn) const;

        /// Logical SHM name (as passed to create()).
        const std::string &shmName() const { return shm_name_; }

        /// Maximum payload that fits in one slot (slot_size - sizeof(SlotHeader)).
        uint32_t maxPayloadSize() const;

        /// Its reader said it reads no more (see RingReaderLine::gone) and
        /// has not come back: what is left in the ring is this writer's from
        /// now on, for good.  True when that is so (also on a later call); false
        /// while a reader reads, or may — then what is in the ring is its to
        /// give back.  For a writer that is about to let go of the ring.
        [[nodiscard]] bool takeBack()
        {
            if (!header_)
                return false;
            uint32_t seen = kReaderGone;
            return header_->reader.gone.compare_exchange_strong(seen, kReaderTakenBack, std::memory_order_acq_rel) ||
                   seen == kReaderTakenBack;
        }

        /// A ring was made again under this one's name in the same object
        /// (see RingWriterLine::incarnation): it is not ours any more.
        /// acquireSlot() gives nothing from then on, and close() leaves it be.
        bool superseded() const
        {
            return header_ && header_->writer.incarnation.load(std::memory_order_relaxed) != incarnation_;
        }

    private:
        ShmRingWriter() = default; // use create()

        /// Mark the ring closed for its reader, then unmap and unlink it.
        void close();

        /// After a write the reader should know about: wake it if it sleeps.
        void wakeReader();

        std::unique_ptr<platform::SharedMemorySegment> shm_;
        RingHeader *header_ = nullptr;
        uint32_t slot_count_ = 0;
        uint32_t slot_size_ = 0;
        uint64_t cached_read_seq_ = 0; // reduce cross-process cache bounce
        std::string shm_name_;
        uint32_t incarnation_ = 0; ///< RingWriterLine::incarnation of the ring this one made


        /// The wake channel the reader left in the ring, once opened.
        std::unique_ptr<ShmWakeSender> wake_;
        uint32_t wake_generation_ = 0; ///< RingWakeLine::generation as last looked at
    };

} // namespace lux::communication::transport
