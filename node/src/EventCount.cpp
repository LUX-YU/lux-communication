#include <lux/communication/detail/EventCount.hpp>

#include <lux/communication/platform/WaitOnWord.hpp>

namespace lux::communication::detail
{
    using platform::WordScope;

    void EventCount::wait(Key key)
    {
        // The word may also change for a wake meant for an earlier wait, or
        // the kernel may return for no reason: what counts is that it moved.
        while (epoch_.load(std::memory_order_acquire) == key)
            platform::waitOnWord(epoch_, key, platform::kWaitForever, WordScope::Process);
        waiters_.fetch_sub(1, std::memory_order_relaxed);
    }

    void EventCount::waitFor(Key key, std::chrono::microseconds timeout)
    {
        const auto until = std::chrono::steady_clock::now() + timeout;
        while (epoch_.load(std::memory_order_acquire) == key)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= until)
                break;
            platform::waitOnWord(epoch_, key, std::chrono::ceil<std::chrono::microseconds>(until - now),
                                 WordScope::Process);
        }
        waiters_.fetch_sub(1, std::memory_order_relaxed);
    }

    void EventCount::wakeAll() noexcept
    {
        epoch_.fetch_add(1, std::memory_order_release);
        platform::wakeAllOnWord(epoch_, WordScope::Process);
    }

    EventCount& lifetimeEvents() noexcept
    {
        // Constant-initialised and never destroyed: notifying it is safe at
        // any time, also while the process exits.
        static constinit EventCount events;
        return events;
    }

} // namespace lux::communication::detail
