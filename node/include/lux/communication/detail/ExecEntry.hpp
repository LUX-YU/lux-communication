#pragma once

#include <cstdint>
#include <memory>

namespace lux::communication
{
    class SubscriberBase;

    /// A message an ordering executor (SeqOrderedExecutor, TimeOrderedExecutor)
    /// has taken from a subscriber and runs the callback on later.  A function
    /// pointer, not a std::function: nothing to allocate besides the message.
    struct ExecEntry
    {
        uint64_t seq = 0;     ///< its place in the executor's delivery order
        uint64_t time_ns = 0; ///< the message's own time (TimedMessage); 0 = it has none
        SubscriberBase* obj = nullptr; ///< the subscriber whose callback it runs
        void (*invoke)(SubscriberBase* obj, std::shared_ptr<void> msg) = nullptr;
        std::shared_ptr<void> msg;

        ExecEntry() noexcept = default;
        ExecEntry(uint64_t s, SubscriberBase* o, void (*inv)(SubscriberBase*, std::shared_ptr<void>), std::shared_ptr<void> m) noexcept
            : seq(s), obj(o), invoke(inv), msg(std::move(m))
        {
        }

        ExecEntry(ExecEntry&&) noexcept            = default;
        ExecEntry& operator=(ExecEntry&&) noexcept = default;
        ExecEntry(const ExecEntry&)                = delete;
        ExecEntry& operator=(const ExecEntry&)     = delete;

        void run() { invoke(obj, std::move(msg)); }
    };

} // namespace lux::communication
