#pragma once
/// MessageCache — the message objects a subscriber is done with, kept to be
/// read into again.
///
/// A large message from another process is read into an object of its own,
/// which the callback gets as a shared_ptr.  Made anew each time, that object
/// costs a fresh allocation the size of the message — on Windows, pages the
/// system has to hand out and zero, one fault per page; on Linux the same
/// for one freed on another thread or larger than malloc keeps — and its
/// buffers (an image's pixels) are allocated and freed with it.  Kept, the
/// next message is read into it: the memory and the buffers stay.
///
/// Only for types whose reading sets the whole of a used object
/// (message::native::ReadsIntoUsed).  An object comes back when the last
/// shared_ptr to it goes, on whichever thread that is; the cache lives as long
/// as any of its objects is out.
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

namespace lux::communication::detail
{
    template <typename T>
    class MessageCache : public std::enable_shared_from_this<MessageCache<T>>
    {
    public:
        /// Objects kept: one being read, one in the callback, one queued.
        static constexpr size_t kKeep = 3;

        MessageCache() { kept_.reserve(kKeep); } // giveBack() never allocates

        /// An object to read the next message into: a kept one, or a new one.
        std::shared_ptr<T> take()
        {
            std::unique_ptr<T> obj;
            {
                std::lock_guard lock(mutex_);
                if (!kept_.empty())
                {
                    obj = std::move(kept_.back());
                    kept_.pop_back();
                }
            }
            if (!obj)
                obj = std::make_unique<T>();
            return std::shared_ptr<T>(obj.release(), Back{this->shared_from_this()});
        }

        size_t keptCount()
        {
            std::lock_guard lock(mutex_);
            return kept_.size();
        }

    private:
        struct Back
        {
            std::shared_ptr<MessageCache> cache;
            void operator()(T* obj) const noexcept { cache->giveBack(std::unique_ptr<T>(obj)); }
        };

        void giveBack(std::unique_ptr<T> obj) noexcept
        {
            {
                std::lock_guard lock(mutex_);
                if (kept_.size() < kKeep)
                {
                    kept_.push_back(std::move(obj));
                    return;
                }
            }
            // obj goes here, outside the lock.
        }

        std::mutex                      mutex_;
        std::vector<std::unique_ptr<T>> kept_;
    };
} // namespace lux::communication::detail
