#pragma once
/// EventCount — waiting for a condition that another thread makes true,
/// without polling and without a lock around the condition.
///
///     waiter:    ec.waitUntil([&] { return done.load(); });
///     notifier:  done.store(true);  ec.notifyAll();
///
/// notifyAll() costs a fence and a load while nobody waits; only a thread
/// that really sleeps makes the notifier go to the kernel.  The waiter
/// announces itself before it looks at the condition and the notifier looks
/// for waiters after it changed the condition, each with a full fence in
/// between, so one of the two always sees the other: a notification cannot
/// fall between the waiter's last look and its sleep.

#include <atomic>
#include <chrono>
#include <cstdint>

#include <lux/communication/visibility.h>

namespace lux::communication::detail
{
    class LUX_COMMUNICATION_PUBLIC EventCount
    {
    public:
        EventCount() = default;
        EventCount(const EventCount &) = delete;
        EventCount &operator=(const EventCount &) = delete;

        /// Wait until @p done() holds.
        template <typename Done>
        void waitUntil(Done &&done)
        {
            while (!done())
            {
                const Key key = prepareWait();
                if (done())
                {
                    cancelWait();
                    return;
                }
                wait(key);
            }
        }

        /// The same, giving up after @p timeout.  Returns what done() last said.
        template <typename Done>
        bool waitUntilFor(Done &&done, std::chrono::microseconds timeout)
        {
            const auto until = std::chrono::steady_clock::now() + timeout;
            while (!done())
            {
                const auto now = std::chrono::steady_clock::now();
                if (now >= until)
                    return false;
                const Key key = prepareWait();
                if (done())
                {
                    cancelWait();
                    return true;
                }
                waitFor(key, std::chrono::duration_cast<std::chrono::microseconds>(until - now));
            }
            return true;
        }

        /// Wake every thread waiting.  Call after making the condition true.
        void notifyAll() noexcept
        {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (waiters_.load(std::memory_order_relaxed) != 0) [[unlikely]]
                wakeAll();
        }

        // ── The steps of a wait, for conditions waitUntil() cannot express ──

        using Key = uint32_t;

        /// From here on a notifyAll() is not missed.  Then look at the
        /// condition, and either cancelWait() or wait().
        Key prepareWait() noexcept
        {
            waiters_.fetch_add(1, std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return epoch_.load(std::memory_order_relaxed);
        }

        void cancelWait() noexcept { waiters_.fetch_sub(1, std::memory_order_relaxed); }

        /// Sleep until a notifyAll() that came after prepareWait() — at once
        /// if one did already.  Ends the wait.
        void wait(Key key);

        /// The same, at most @p timeout.  Ends the wait either way.
        void waitFor(Key key, std::chrono::microseconds timeout);

    private:
        void wakeAll() noexcept;

        std::atomic<uint32_t> epoch_{0};   ///< bumped by every notifyAll() that finds a waiter
        std::atomic<uint32_t> waiters_{0}; ///< threads between prepareWait() and the end of their wait
    };

    /// The EventCount for waits that end an object's life: "until nobody
    /// holds it", "until the other stop() is done", "until no thread runs
    /// this executor".  The waiter may destroy the object as soon as it sees
    /// the condition — before the notifier, which made it true a moment
    /// earlier, has got round to notifying.  So the notifier must not touch
    /// the object after that, and notifies this one instead, which lives as
    /// long as the process.  Shared by all such waits: they are rare, and a
    /// waiter woken for another one looks at its condition and sleeps again.
    LUX_COMMUNICATION_PUBLIC EventCount& lifetimeEvents() noexcept;

} // namespace lux::communication::detail
