#pragma once
#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/transport/ShmRingBuffer.hpp>
#include <lux/communication/visibility.h>
#include <lux/communication/ShmError.hpp>
#include <chrono>
#include <memory>
#include <string>

namespace lux::communication::transport
{
    /// SPSC ring-buffer reader — the Subscriber side.
    ///
    /// Opens an existing shared-memory ring (created by ShmRingWriter) and
    /// provides the SPSC read protocol with a zero-copy ReadView API.
    class LUX_COMMUNICATION_PUBLIC ShmRingReader
    {
    public:
        /// Open an existing SHM ring.
        /// @param shm_name  Logical name (must match the writer's name).
        /// @return The reader, or NotFound (no such ring: not yet, or not any
        ///         more), InvalidHeader (still being created, or not a ring),
        ///         SizeMismatch (its header describes more slots than the
        ///         segment holds).
        [[nodiscard]] static ShmResult<ShmRingReader> open(const std::string &shm_name);

        ~ShmRingReader();

        ShmRingReader(const ShmRingReader &) = delete;
        ShmRingReader &operator=(const ShmRingReader &) = delete;
        ShmRingReader(ShmRingReader &&other) noexcept;
        ShmRingReader &operator=(ShmRingReader &&other) noexcept;

        /// Zero-copy view of one message in the ring.
        ///
        /// Move-only RAII handle, and the only way to give the slot back: it
        /// is released (marked FREE, read_seq advanced) when the view is
        /// destroyed or release()d.  A view therefore cannot be leaked, which
        /// matters because a held view blocks every later acquireReadView().
        ///
        /// The reader must outlive (and not be moved during) its view.
        class ReadView
        {
        public:
            ReadView() = default;
            ~ReadView() { release(); }

            ReadView(const ReadView &) = delete;
            ReadView &operator=(const ReadView &) = delete;

            ReadView(ReadView &&o) noexcept
                : owner_(o.owner_), data_(o.data_), size_(o.size_)
            {
                o.forget();
            }

            ReadView &operator=(ReadView &&o) noexcept
            {
                if (this != &o)
                {
                    release();
                    owner_ = o.owner_;
                    data_ = o.data_;
                    size_ = o.size_;
                    o.forget();
                }
                return *this;
            }

            /// True when the view refers to a message.
            explicit operator bool() const { return data_ != nullptr; }

            /// The slot payload (FrameHeader + serialised bytes); nullptr when empty.
            const void *data() const { return data_; }
            uint32_t size() const { return size_; }

            /// Hand the slot back now.  Idempotent; the view becomes empty.
            void release();

        private:
            friend class ShmRingReader;
            ReadView(ShmRingReader *owner, const void *data, uint32_t size)
                : owner_(owner), data_(data), size_(size) {}

            void forget()
            {
                owner_ = nullptr;
                data_ = nullptr;
                size_ = 0;
            }

            ShmRingReader *owner_ = nullptr;
            const void *data_ = nullptr;
            uint32_t size_ = 0;
        };

        /// The next readable slot, or an empty view when there is none.  Never
        /// waits: a thread that reads rings sleeps on a wake channel of its
        /// own (advertiseWake()), shared by all of them.
        ///
        /// Only one view may be outstanding at a time: acquiring while a view
        /// is still held is a programming error (asserts in debug builds,
        /// returns an empty view otherwise).
        [[nodiscard]] ReadView acquireReadView();

        /// Has the writer let go of this ring?  Nothing more will arrive on it
        /// (what is already in it can still be read); a ring the writer creates
        /// afterwards under the same name is a different one and must be opened anew.
        bool closed() const;

        /// Tell the writer how to wake the thread that reads this ring: the
        /// name of that thread's ShmWakeReceiver.  For a reader that reads
        /// several rings on one thread and so cannot block on any one.
        void advertiseWake(const std::string &channel_name);

        /// Whether the writer wakes that thread after writing.  False until
        /// advertiseWake(), and when the writer could not open the channel:
        /// the ring then has to be polled.
        bool writerWakes() const;

        /// This reader reads no more, for good (it unsubscribes): what is
        /// left in the ring is for the writer to give back.  After the last read.
        void markGone() { header_->reader.gone.store(kReaderGone, std::memory_order_release); }

        /// Reading again after markGone(): the node that let go of the ring
        /// has a subscriber for it again (the publisher kept it).  Before the
        /// first read.  False when the writer has taken back what was left
        /// meanwhile (ShmRingWriter::takeBack()): this ring is over, and is
        /// not to be read — the writer makes another when it has a use for one.
        [[nodiscard]] bool markPresent()
        {
            uint32_t seen = kReaderGone;
            return header_->reader.gone.compare_exchange_strong(seen, kReaderPresent, std::memory_order_acq_rel) ||
                   seen == kReaderPresent;
        }

        /// Logical SHM name.
        const std::string &shmName() const { return shm_name_; }

    private:
        ShmRingReader() = default; // use open()

        /// Mark the held slot FREE and advance read_seq (called by ReadView).
        void releaseView();

        std::unique_ptr<platform::SharedMemorySegment> shm_;
        RingHeader *header_ = nullptr;
        uint32_t slot_count_ = 0;
        uint32_t slot_size_ = 0;
        bool view_held_ = false;
        uint32_t incarnation_ = 0; ///< RingWriterLine::incarnation of the ring opened
        std::string shm_name_;

    };

    inline void ShmRingReader::ReadView::release()
    {
        if (owner_)
            owner_->releaseView();
        forget();
    }

} // namespace lux::communication::transport
