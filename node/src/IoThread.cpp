#include "lux/communication/IoThread.hpp"

#include <algorithm>

#include "lux/communication/detail/CpuRelax.hpp"

namespace lux::communication
{
    using std::chrono::microseconds;
    using std::chrono::milliseconds;

    IoThread::IoThread(transport::IoReactor& reactor, const NodeOptions& opts)
        : reactor_(reactor), opts_(opts),
          wake_(/*shared=*/opts.reach >= Reach::Machine) // only then is there anybody outside to wake it
    {
        // Ring writers in other processes reach the thread through this,
        // wherever it sleeps: it always sleeps in the reactor.
        if (wake_.source() != transport::IoReactor::kNoSource)
            reactor_.addSource(wake_.source(), [this] { wake_.drain(); });
    }

    IoThread::~IoThread()
    {
        stop();
        if (wake_.source() != transport::IoReactor::kNoSource)
            reactor_.removeSource(wake_.source());
    }

    uint64_t IoThread::registerPoller(PollFn fn)
    {
        uint64_t handle;
        {
            std::lock_guard lock(poll_mutex_);
            handle = next_handle_++;
            auto entry = std::make_shared<PollEntry>();
            entry->handle = handle;
            entry->fn = std::move(fn);
            poll_entries_.push_back(std::move(entry));
            poll_version_.fetch_add(1, std::memory_order_release);
        }
        start();
        wake(); // it gets its first call now, not when the thread next wakes up
        return handle;
    }

    void IoThread::unregisterPoller(uint64_t handle)
    {
        {
            std::lock_guard lock(poll_mutex_);
            std::erase_if(poll_entries_, [handle](const std::shared_ptr<PollEntry>& e) {
                if (e->handle != handle)
                    return false;
                e->removed.store(true, std::memory_order_seq_cst); // a round under way skips it
                return true;
            });
            poll_version_.fetch_add(1, std::memory_order_release);
        }
        // A round under way may be running it: settle() waits for that round
        // (and returns at once on the IO thread itself).
        settle();
    }

    void IoThread::settle()
    {
        if (std::this_thread::get_id() == io_thread_id_.load(std::memory_order_acquire))
            return; // asked from one of its own callbacks: that one is running, by definition

        // The caller has taken away what must not run any more (a poller, a
        // socket).  A round that begins from now on does not find it; only
        // one under way may have, so that one is waited for.  (The thread
        // marks the round, then looks; we removed, then look at the mark.)
        const uint64_t seen = round_.load(std::memory_order_seq_cst);
        if ((seen & 1) == 0)
            return;
        reactor_.wakeup(); // it may be waiting on the sockets
        round_events_.waitUntil([&] { return round_.load(std::memory_order_acquire) != seen; });
    }

    void IoThread::wake()
    {
        reactor_.wakeup(); // the thread sleeps nowhere else
    }

    void IoThread::start()
    {
        if (running_.load(std::memory_order_acquire))
            return; // already running: the usual case, every endpoint asks

        std::lock_guard lock(thread_mutex_);
        if (running_.load(std::memory_order_relaxed))
            return;
        running_.store(true, std::memory_order_release);
        io_thread_ = std::thread([this]
        {
            io_thread_id_.store(std::this_thread::get_id(), std::memory_order_release);
            ioLoop();
        });
    }

    void IoThread::stop()
    {
        // The thread object is taken under the lock start() assigns it
        // under: a stop() that comes while start() is at it waits, and joins
        // what start() made.
        std::thread thread;
        {
            std::lock_guard lock(thread_mutex_);
            if (!running_.exchange(false))
                return; // already stopped
            thread = std::move(io_thread_);
        }

        wake();
        if (thread.joinable())
            thread.join();
        io_thread_id_.store(std::thread::id{}, std::memory_order_release);
    }

    namespace
    {
        /// Marks a round of the IO thread for settle().
        struct Round
        {
            std::atomic<uint64_t>& count;
            detail::EventCount&    ended;
            Round(std::atomic<uint64_t>& c, detail::EventCount& e) : count(c), ended(e)
            {
                count.fetch_add(1, std::memory_order_seq_cst);
            }
            ~Round()
            {
                count.fetch_add(1, std::memory_order_seq_cst);
                ended.notifyAll();
            }
        };
    }

    microseconds IoThread::pass()
    {
        Round round(round_, round_events_);

        bool worked = reactor_.pollOnce(milliseconds{0}) > 0;

        // Run without the lock: a poller may register or remove pollers.  From
        // the thread's copy of the list, taken again when the list changed.
        if (poll_version_.load(std::memory_order_acquire) != entries_version_)
        {
            std::lock_guard lock(poll_mutex_);
            entries_ = poll_entries_;
            entries_version_ = poll_version_.load(std::memory_order_relaxed);
        }
        microseconds wait = kNoHurry;
        for (const auto& entry : entries_)
        {
            if (entry->removed.load(std::memory_order_seq_cst))
                continue; // removed by a poller before it in this round
            const microseconds w = entry->fn();
            if (w.count() <= 0)
                worked = true;
            else
                wait = std::min(wait, w);
        }
        return worked ? microseconds{0} : wait;
    }

    void IoThread::ioLoop()
    {
        using Clock = std::chrono::steady_clock;
        bool woke_soon = false; // the last sleep was short: work may be coming fast
        while (running_.load(std::memory_order_relaxed))
        {
            microseconds wait = pass();
            if (wait.count() <= 0)
            {
                // Woken with work soon after going to sleep: look again for a
                // while before the next sleep (see spin_).
                if (woke_soon && spin_.count() == 0)
                    spin_ = kFirstSpin;
                woke_soon = false;
                continue; // more may be waiting
            }
            woke_soon = false;

            // Look again for a while, as long as that pays.
            if (spin_.count() > 0)
            {
                const auto until = Clock::now() + spin_;
                do
                {
                    detail::cpuRelax();
                    wait = pass();
                } while (wait.count() > 0 && Clock::now() < until && running_.load(std::memory_order_relaxed));
                if (wait.count() <= 0)
                {
                    spin_ = std::min(spin_ * 2, kMaxSpin);
                    continue;
                }
                spin_ /= 2;
            }

            // About to sleep: say so, then look once more — a ring writer
            // that missed the announcement wrote before this second look.
            wake_.prepare();
            wait = pass();
            if (wait.count() <= 0 || !running_.load(std::memory_order_relaxed))
            {
                wake_.cancel();
                continue;
            }

            // Asleep, it holds no poller (one removed meanwhile goes now).
            entries_.clear();
            entries_version_ = kNoCopy;

            // One wait for everything: the sockets, the ring writers of
            // other processes (the wake channel, a source of the reactor),
            // and wake() from this one.
            const auto slept_from = Clock::now();
            {
                Round round(round_, round_events_);
                reactor_.pollOnce(std::chrono::ceil<milliseconds>(wait));
            }
            wake_.cancel();
            woke_soon = Clock::now() - slept_from < 2 * kMaxSpin;
        }
    }
}
