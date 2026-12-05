#pragma once
/// MultiThreadedCore — what MultiThreadedExecutor (the public class) runs on.

#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <lux/communication/ExecutorCore.hpp>
#include <lux/communication/detail/Gate.hpp>
#include <lux/cxx/concurrent/ThreadPool.hpp>

namespace lux::communication
{
    /// Runs callbacks on a pool of worker threads, as rclcpp's
    /// MultiThreadedExecutor does:
    ///
    /// - A MutuallyExclusive group (a node's default group is one) runs one
    ///   callback at a time, on whichever worker is free; different groups
    ///   run at the same time.
    /// - A Reentrant group's callbacks run at the same time, the same
    ///   subscriber's included — in no particular order.
    ///
    /// spin() returns once the callbacks it handed to the pool have finished
    /// as well.  spinOnce(), spinSome() and spinAll() run callbacks on the
    /// calling thread, as rclcpp's do.
    class LUX_COMMUNICATION_PUBLIC MultiThreadedCore : public ExecutorCore
    {
    public:
        /// @p number_of_threads: how many callbacks may run at once; 0 = as
        /// many as the machine has cores, at least 2 (rclcpp's default).
        explicit MultiThreadedCore(size_t number_of_threads = 0);
        ~MultiThreadedCore() override;

    protected:
        void onReady(SubscriberBase *sub) override;
        void afterSpin() override;
        void purge(SubscriberBase *sub) override;
        void quiesce() override;
        void resume() override;
        void workerWaiting(bool waiting) override;

    private:
        /// A subscriber's turn, handed to the pool.  Cancelled when the
        /// subscriber is let go of (purge()) before a worker has started it.
        struct Turn
        {
            SubscriberBase      *sub   = nullptr;
            const CallbackGroup *group = nullptr; ///< its MutuallyExclusive group; null for a Reentrant one
            std::atomic<bool>    cancelled{false};
        };

        /// A MutuallyExclusive group: whether one of its turns is handed over
        /// or running, and the subscribers ready meanwhile, in order.
        struct GroupState
        {
            bool                         busy = false;
            std::deque<SubscriberBase *> waiting;
        };

        /// Record @p turn as handed over; turns_mutex_ held.  hand() then
        /// gives it to the pool, outside the lock.
        std::shared_ptr<Turn> queue(SubscriberBase *sub, const CallbackGroup *group);
        void                  hand(std::shared_ptr<Turn> turn);

        void run(Turn &turn);

        lux::cxx::ThreadPool thread_pool_;

        std::mutex turns_mutex_;
        /// Turns handed over and not started, by subscriber: a Reentrant one
        /// may have several.
        std::unordered_map<SubscriberBase *, std::vector<std::shared_ptr<Turn>>> queued_;
        std::unordered_map<const CallbackGroup *, GroupState>                    groups_;

        /// Workers pass it to run a turn; the running thread shuts it while
        /// it does what other threads asked for (quiesce() .. resume()).  A
        /// worker waiting for a request steps out meanwhile.
        detail::Gate        gate_;
        detail::Gate::Count inside_{0};

        /// Turns handed over and not finished (cancelled ones included):
        /// what spin() waits for at the end.
        std::atomic<size_t> pending_{0};
    };
} // namespace lux::communication
