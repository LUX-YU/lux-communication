#pragma once
/// IoThread — the one thread per node on which everything arrives from other
/// processes and machines: it reads the shared-memory rings of the node's
/// subscribers, drives the reactor for its sockets, and runs their timers.
///
/// It sleeps until there is something to do, in one wait: the reactor, which
/// watches the sockets and the wake channel ring writers in other processes
/// use (wakeName()), and returns for wake().

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <lux/communication/NodeOptions.hpp>
#include <lux/communication/detail/EventCount.hpp>
#include <lux/communication/transport/IoReactor.hpp>
#include <lux/communication/transport/ShmWake.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication
{
    /// Something the IO thread does over and over.  Returns how long it can
    /// do without the next call when nothing wakes the thread before: zero
    /// when it just found work (so call again at once), otherwise the time
    /// until its next deadline, or kNoHurry.
    using PollFn = std::function<std::chrono::microseconds()>;

    class LUX_COMMUNICATION_PUBLIC IoThread
    {
    public:
        /// For a poller that only has something to do when woken.
        static constexpr std::chrono::microseconds kNoHurry{200'000};

        explicit IoThread(transport::IoReactor& reactor, const NodeOptions& opts = {});
        ~IoThread();

        IoThread(const IoThread&)            = delete;
        IoThread& operator=(const IoThread&) = delete;

        /// Have @p fn called on the IO thread from now on; starts the thread
        /// if need be.  Returns a handle for unregisterPoller().  Also from a
        /// poller.
        uint64_t registerPoller(PollFn fn);

        /// Returns once the poller is not running and will not run again —
        /// except when called on the IO thread (from a poller, the poller
        /// itself included), which cannot wait for itself: then only that it
        /// will not run again.
        void unregisterPoller(uint64_t handle);

        /// Returns once nothing that was already running on the IO thread
        /// when called still is: no poller, and no reactor callback.
        void settle();

        /// Have the thread go round once now (new work for a poller, a
        /// socket added).
        void wake();

        /// What a ring writer opens to wake this thread (ShmWakeSender);
        /// empty when it cannot be reached from other processes and has to
        /// poll its rings.
        const std::string& wakeName() const { return wake_.name(); }

        /// The longest a poller should let the thread sleep when a ring
        /// writer cannot wake it.
        std::chrono::microseconds pollInterval() const
        {
            return opts_.shm.poll_interval;
        }

        void start();

        /// Stop the thread and join it.
        void stop();

        bool isRunning() const { return running_.load(std::memory_order_relaxed); }

    private:
        void ioLoop();

        /// One round: sockets that are ready, then every poller.  Returns
        /// zero when any of it found work, else how long the pollers can wait.
        std::chrono::microseconds pass();

        transport::IoReactor& reactor_;
        NodeOptions           opts_;

        /// Shared with a round that is running it: pollers run without the
        /// lock (a poller may register or remove pollers), from a copy of
        /// the list, and one removed meanwhile is skipped.
        struct PollEntry
        {
            uint64_t          handle;
            PollFn            fn;
            std::atomic<bool> removed{false};
        };

        /// Odd while the IO thread is in a round (running pollers and reactor
        /// callbacks, or waiting in the reactor, where callbacks run too),
        /// even in between.  A counter rather than a lock held for the round:
        /// the thread is in a round nearly all the time, and would hardly
        /// ever let a waiter in.
        std::atomic<uint64_t>  round_{0};
        detail::EventCount     round_events_; ///< notified when a round ends
        std::mutex                              poll_mutex_;
        std::vector<std::shared_ptr<PollEntry>> poll_entries_;
        uint64_t               next_handle_{1};
        /// Bumped (under poll_mutex_) whenever poll_entries_ changes.
        std::atomic<uint64_t>  poll_version_{0};

        // The thread's own copy of poll_entries_, taken again only when it
        // changed — and dropped before the thread sleeps, so that a poller
        // removed meanwhile is not held on to.
        static constexpr uint64_t               kNoCopy = ~uint64_t{0};
        std::vector<std::shared_ptr<PollEntry>> entries_;
        uint64_t                                entries_version_ = kNoCopy;

        /// How long the thread looks again before it sleeps.  Going to sleep
        /// and being woken costs the writer a system call and this thread a
        /// wake-up; when messages come faster than that, it is cheaper to
        /// look again.  Adapts: doubled when the look found work, halved when
        /// it did not, and started again when the thread is woken with work
        /// soon after it went to sleep.  (The IO thread's own.)
        std::chrono::microseconds spin_{0};
        static constexpr std::chrono::microseconds kMaxSpin{50};
        static constexpr std::chrono::microseconds kFirstSpin{10};

        transport::ShmWakeReceiver wake_;

        // start() and stop() from different threads (a node's first remote
        // endpoint being made while the node is stopped): one at a time.
        std::mutex        thread_mutex_;
        std::thread       io_thread_;   ///< thread_mutex_
        std::atomic<bool> running_{false};
        /// The thread's id, said by the thread itself: settle() asks whether
        /// it is on it without looking at io_thread_.
        std::atomic<std::thread::id> io_thread_id_{};
    };
}
