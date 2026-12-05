#pragma once
/// The bytes of a message from another process, kept until the executor
/// reads them into the message.
///
/// A message from another process arrives on the node's IO thread and is
/// taken by an executor thread.  Read into a message on the IO thread, it
/// would be allocated there and freed on the executor thread once the
/// callback is done with it — and two threads that do nothing but allocate
/// and free for each other make glibc's allocator take a lock for every
/// call: a subscriber of such messages tops out at about 1.4 M a second.
/// So the IO thread only copies the bytes into a frame, and the executor
/// thread reads them into the message just before the callback, where the
/// message is allocated and freed by one thread.
///
/// The frames themselves go round: the IO thread takes them, whoever takes
/// the message from the queue gives the frame back, and the IO thread picks
/// up what was given back.  In a steady stream nothing is allocated.
///
/// The subscribers of one node on one topic share a pool, and a frame: each
/// queues a reference (FrameRef::share()), and the last one let go of gives
/// it back.  Each holds the pool too (a shared_ptr), as long as its queue may
/// hold frames of it.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <utility>

namespace lux::communication::detail
{
    class FramePool;

    /// One message's bytes, and how to read them.  The bytes follow it.
    struct Frame
    {
        Frame*     next = nullptr; ///< in a list of the pool
        FramePool* pool = nullptr;
        bool (*read)(void* msg, const void* bytes, size_t size) = nullptr;
        std::atomic<uint32_t> refs{0}; ///< FrameRefs to it
        uint32_t size = 0;
        uint32_t capacity = 0;

        std::byte*       bytes() { return reinterpret_cast<std::byte*>(this + 1); }
        const std::byte* bytes() const { return reinterpret_cast<const std::byte*>(this + 1); }
    };

    /// A frame on its way to the executor: given back to its pool when this
    /// goes, whichever way that is (read, dropped, thrown away with the queue).
    class FrameRef
    {
    public:
        FrameRef() noexcept = default;
        explicit FrameRef(Frame* f) noexcept : f_(f) {}
        FrameRef(FrameRef&& o) noexcept : f_(std::exchange(o.f_, nullptr)) {}
        FrameRef& operator=(FrameRef&& o) noexcept
        {
            if (this != &o)
            {
                reset();
                f_ = std::exchange(o.f_, nullptr);
            }
            return *this;
        }
        FrameRef(const FrameRef&) = delete;
        FrameRef& operator=(const FrameRef&) = delete;
        ~FrameRef() { reset(); }

        explicit operator bool() const noexcept { return f_ != nullptr; }

        /// Another reference to the same frame, for another subscriber.
        FrameRef share() const noexcept
        {
            f_->refs.fetch_add(1, std::memory_order_relaxed);
            return FrameRef(f_);
        }

        /// Read the bytes into @p msg (a default-constructed message).
        bool readInto(void* msg) const { return f_->read(msg, f_->bytes(), f_->size); }

        inline void reset() noexcept;

    private:
        Frame* f_ = nullptr;
    };

    class FramePool
    {
    public:
        /// Frames up to this size are kept for reuse; a larger message is
        /// read where it arrives, as before (there are few of them a second).
        static constexpr size_t kMaxFrame = 4096;

        FramePool() = default;
        FramePool(const FramePool&) = delete;
        FramePool& operator=(const FramePool&) = delete;
        ~FramePool()
        {
            freeList(local_);
            freeList(returned_.exchange(nullptr, std::memory_order_acquire));
        }

        /// A frame holding a copy of @p size bytes (at most kMaxFrame), read
        /// by @p read.  From one thread at a time: the node's IO thread.
        FrameRef take(const void* bytes, size_t size, bool (*read)(void*, const void*, size_t))
        {
            Frame* f = local_;
            if (!f)
                f = local_ = collect();
            if (f)
            {
                local_ = f->next;
                if (f->capacity < size)
                {
                    release(f);
                    f = nullptr;
                }
            }
            if (!f)
                f = allocate(size);
            f->next = nullptr;
            f->refs.store(1, std::memory_order_relaxed);
            f->read = read;
            f->size = static_cast<uint32_t>(size);
            std::memcpy(f->bytes(), bytes, size);
            return FrameRef(f);
        }

        /// From any thread.
        void give(Frame* f) noexcept
        {
            Frame* head = returned_.load(std::memory_order_relaxed);
            do
                f->next = head;
            while (!returned_.compare_exchange_weak(head, f, std::memory_order_release, std::memory_order_relaxed));
        }

    private:
        /// At most this many frames wait for reuse; after a backlog has
        /// drained, the rest are freed (by the thread that allocated them).
        static constexpr size_t kMaxIdle = 1024;

        /// What was given back since last time, trimmed to kMaxIdle.
        Frame* collect()
        {
            Frame* list = returned_.exchange(nullptr, std::memory_order_acquire);
            Frame* last = list;
            for (size_t n = 1; last && n < kMaxIdle; ++n)
                last = last->next;
            if (last)
            {
                freeList(last->next);
                last->next = nullptr;
            }
            return list;
        }

        Frame* allocate(size_t size)
        {
            size_t capacity = 256;
            while (capacity < size)
                capacity *= 2;
            void* mem = ::operator new(sizeof(Frame) + capacity, std::align_val_t{alignof(std::max_align_t)});
            Frame* f = new (mem) Frame;
            f->pool = this;
            f->capacity = static_cast<uint32_t>(capacity);
            return f;
        }

        static void release(Frame* f) noexcept
        {
            f->~Frame();
            ::operator delete(static_cast<void*>(f), std::align_val_t{alignof(std::max_align_t)});
        }

        static void freeList(Frame* f) noexcept
        {
            while (f)
            {
                Frame* next = f->next;
                release(f);
                f = next;
            }
        }

        Frame*              local_ = nullptr; ///< the taking thread's own
        std::atomic<Frame*> returned_{nullptr};
    };

    inline void FrameRef::reset() noexcept
    {
        if (Frame* f = std::exchange(f_, nullptr))
            if (f->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
                f->pool->give(f);
    }
}
