#include "lux/communication/ExecutorCore.hpp"
#include "lux/communication/CallbackGroupImpl.hpp"
#include "lux/communication/NodeImpl.hpp"
#include "lux/communication/SubscriberBase.hpp"
#include "lux/communication/detail/CpuRelax.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>
#include <utility>

namespace lux::communication
{
    namespace
    {
        /// The subscriber whose take() this thread is inside, if any.
        thread_local SubscriberBase* tl_taking = nullptr;

        using Clock = std::chrono::steady_clock;
    }

    // ── RunScope ──

    ExecutorCore::RunScope*& ExecutorCore::RunScope::current()
    {
        thread_local RunScope* innermost = nullptr;
        return innermost;
    }

    ExecutorCore::RunScope::RunScope(ExecutorCore& exec, As as)
        : exec_(exec), as_(as), outer_(current())
    {
        current() = this;
    }

    ExecutorCore::RunScope::~RunScope()
    {
        current() = outer_;
        if (as_ == As::Spinner)
            exec_.leave();
    }

    void ExecutorCore::leave()
    {
        active_.store(false, std::memory_order_release);
        // One who asked for something may do it now (see atSafePoint()), and
        // shutdown() may go on.  Not *this any more: its destructor may be
        // going on already.
        detail::lifetimeEvents().notifyAll();
    }

    bool ExecutorCore::runningHere() const
    {
        for (auto* s = RunScope::current(); s; s = s->outer_)
            if (&s->exec_ == this)
                return true;
        return false;
    }

    // ── Waiting while serving ──

    void ExecutorCore::countWaitingWorker(int delta)
    {
        // A worker cannot serve requests; it says that the thread which
        // does need not wait for it (see quiesce()).
        for (auto* s = RunScope::current(); s; s = s->outer_)
        {
            if (s->as_ != RunScope::As::Worker)
                continue;
            s->exec_.workerWaiting(delta > 0);
            s->exec_.progress_.notifyAll();
        }
    }

    void ExecutorCore::serveFromCallback()
    {
        // Inside a callback this thread holds no subscriber but the one whose
        // take() it is in, which drop() knows about, and those of the
        // round, which drop() clears: as good a safe point as the one
        // between two turns.
        for (auto* s = RunScope::current(); s; s = s->outer_)
            if (s->as_ == RunScope::As::Spinner)
                s->exec_.servicePending();
    }

    ExecutorCore::ServingWait::ServingWait()  { countWaitingWorker(+1); }
    ExecutorCore::ServingWait::~ServingWait() { countWaitingWorker(-1); }

    void ExecutorCore::ServingWait::serve()
    {
        serveFromCallback();
    }

    bool ExecutorCore::ServingWait::requestsPending() const
    {
        for (auto* s = RunScope::current(); s; s = s->outer_)
            if (s->as_ == RunScope::As::Spinner && s->exec_.requests_pending_.load(std::memory_order_seq_cst))
                return true;
        return false;
    }


// ── Nodes ──

    ExecutorCore::ExecutorCore() = default;

    ExecutorCore::~ExecutorCore()
    {
        shutdown(); // the derived destructor has done so already
    }

    bool ExecutorCore::addNode(Node& node)
    {
        {
            std::lock_guard<std::mutex> lock(nodes_mutex_);
            const auto idx = nodes_.insert(&node);
            // The node says whose it is: another executor may be adding it
            // on another thread, and only one of us gets it.
            if (ExecutorCore* owner = detail::implOf(node).claimExecutor(idx, this))
            {
                nodes_.erase(idx);
                return owner == this; // ours already; or another's: as in rclcpp, it is not taken from there
            }
        }
        // A node of a domain that was shut down: as rclcpp's executor on a
        // context that was, this one does not spin (see holdsShutDownNode()).
        if (!node.domain().ok())
            stop();

        // Whatever arrived before now was queued with nobody to tell.  Done
        // at a safe point, like release(): a subscriber that is being
        // stopped meanwhile is then either told first and forgotten after,
        // or seen to be stopped and left alone — never put on the ready
        // queue after it was taken off for good.
        atSafePoint([&]
        {
            for (auto* group : detail::implOf(node).callbackGroups())
            {
                detail::implOf(*group).foreachSubscriber([group](SubscriberBase* sub)
                {
                    if (!sub->stopped_.load(std::memory_order_acquire))
                        CallbackGroup::Impl::notify(*group, sub);
                });
            }
        });
        return true;
    }

    void ExecutorCore::removeNode(Node& node)
    {
        {
            std::lock_guard<std::mutex> lock(nodes_mutex_);
            const auto place = detail::implOf(node).executorPlace();
            if (place.executor != this || !nodes_.erase(place.id))
                return;
        }
        detach(node);
    }

    void ExecutorCore::detach(Node& node)
    {
        // The subscribers we may hold a reference to.  Taken before the
        // executor is off the callback groups: a subscriber that goes away
        // meanwhile either still finds us there and has itself released, or
        // is in this list and waits for the unpin below.
        const std::vector<SubscriberBase*> subs = detail::implOf(node).pinSubscribers();

        // From here on nobody is told about new messages, and none is numbered.
        detail::implOf(node).releaseExecutor();

        // Those already on their way to a subscriber finish with this executor.
        for (auto* sub : subs)
            sub->settleProducers();

        if (!subs.empty())
        {
            atSafePoint([&]
            {
                for (auto* sub : subs)
                    drop(sub);
            });
        }

        // What is still queued carries our numbers.
        for (auto* sub : subs)
        {
            sub->unnumberQueued(*this);
            Node::Impl::unpin(sub);
        }
        wakeup();
    }


    // ── Running ──

    void ExecutorCore::spin()
    {
        (void)runUntilStopped(/*consume=*/true);
    }

    void ExecutorCore::spinOnce(std::chrono::nanoseconds timeout)
    {
        runOnce(timeout);
    }

    void ExecutorCore::spinSome(std::chrono::nanoseconds max_duration)
    {
        runReady(max_duration, /*again=*/false);
    }

    void ExecutorCore::spinAll(std::chrono::nanoseconds max_duration)
    {
        if (max_duration.count() < 0)
            return; // rclcpp throws
        runReady(max_duration, /*again=*/true);
    }

    bool ExecutorCore::runUntilStopped(bool consume)
    {
        if (runningHere() || !enter())
            return false; // one of our callbacks, or another thread runs us

        auto stopAsked = [&]
        {
            if (!stop_requested_.load(std::memory_order_acquire))
                return false;
            if (consume)
                stop_requested_.store(false, std::memory_order_relaxed);
            return true;
        };

        bool stopped = false;
        {
            RunScope scope(*this);
            call_           = Call::Spin;
            callbacks_left_ = std::numeric_limits<size_t>::max();
            until_          = Clock::time_point::max();
            // Looked at first: a stop() that came before this spin() began,
            // or a node of a domain that was shut down.
            stopped = stopAsked() || holdsShutDownNode();
            SubscriberBase* first = nullptr;
            while (!stopped)
            {
                // A subscriber taken by the wait has its turn (or is handed
                // back) in this round, stop() or not.
                round(std::exchange(first, nullptr), kMaxReadyPerRound);
                if ((stopped = stopAsked()))
                    break;
                // Rearmed subscribers and new ones have rung the doorbell, so
                // this returns at once while there is work.
                first = waitForWork(Clock::time_point::max());
            }
            // Still running the executor: the destructor waits for this too.
            afterSpin();
            call_ = Call::None;
        }
        return stopped;
    }

    void ExecutorCore::runOnce(std::chrono::nanoseconds timeout)
    {
        const auto deadline = timeout.count() < 0 ? Clock::time_point::max()
                                                  : Clock::now() + std::chrono::ceil<Clock::duration>(timeout);
        if (runningHere())
            return; // from one of our callbacks
        if (!enter())
        {
            // Another thread runs us: spinOnce() waits for it to leave, as it
            // would wait for work.
            const auto now = Clock::now();
            if (now >= deadline)
                return;
            if (deadline == Clock::time_point::max())
                detail::lifetimeEvents().waitUntil([this] { return enter(); });
            else if (!detail::lifetimeEvents().waitUntilFor([this] { return enter(); },
                                                            std::chrono::ceil<std::chrono::microseconds>(deadline - now)))
                return;
        }

        RunScope scope(*this);
        call_           = Call::Once;
        callbacks_left_ = 1;
        until_          = Clock::time_point::max();
        SubscriberBase* first = nullptr;
        for (;;)
        {
            round(std::exchange(first, nullptr), kMaxReadyPerRound);
            if (callbacks_left_ == 0)
                break; // its one callback
            // Nothing run yet.  A token left over (a wakeup nobody spun for)
            // ends a wait early: the time is what counts.
            if (Clock::now() >= deadline)
                break;
            first = waitForWork(deadline);
        }
        call_ = Call::None;
    }

    void ExecutorCore::runReady(std::chrono::nanoseconds max_duration, bool again)
    {
        if (runningHere() || !enter())
            return; // one of our callbacks, or another thread runs us: what is ready is its to run

        RunScope scope(*this);
        call_           = Call::Some;
        callbacks_left_ = std::numeric_limits<size_t>::max();
        until_          = max_duration.count() > 0 ? Clock::now() + std::chrono::ceil<Clock::duration>(max_duration)
                                                   : Clock::time_point::max();
        while (passOverReady() && again && mayRunCallback())
        {
        }
        call_ = Call::None;
    }

    bool ExecutorCore::passOverReady()
    {
        // The subscribers ready as the pass begins, and no others: one that
        // is put back meanwhile (a callback published to it) waits for the
        // next call.  Each takes what it has queued as its turn begins.
        // An executor whose turns stay bounded here too may ask for more
        // rounds of the same pass (passUnfinished()): those queued again,
        // by their turn or by a callback, then have another.
        const size_t before = callbacks_left_;
        beginPass();
        size_t left = ready_queue_.size_approx();
        bool   held = true; // the executor's own: those due run even with no subscriber ready
        while (left > 0 || held)
        {
            size_t taken = 0;
            round(nullptr, left, &taken);
            held = false;
            if (taken == 0 || cutShort())
                break;
            left -= taken < left ? taken : left;
            if (left == 0 && passUnfinished())
                left = ready_queue_.size_approx();
        }
        return callbacks_left_ != before;
    }

    bool ExecutorCore::round(SubscriberBase* first, size_t most, size_t* taken)
    {
        // Each subscriber with messages now gets one turn.  One that still
        // has messages after it queues up again, behind those waiting
        // already: it has its next turn in the next round.
        round_size_ = 0;
        if (first)
            round_[round_size_++] = first;
        servicePending(); // a drop() meanwhile clears its entry in round_
        if (most > kMaxReadyPerRound)
            most = kMaxReadyPerRound;
        while (round_size_ < most && tryTakeReady(round_[round_size_]))
            ++round_size_;
        if (taken)
            *taken = round_size_;

        bool did = false;
        for (size_t i = 0; i < round_size_; ++i)
        {
            if (cutShort())
            {
                // Hand the turns not taken back: still due, for whoever runs
                // the executor next.
                for (size_t j = i; j < round_size_; ++j)
                    if (auto* sub = std::exchange(round_[j], nullptr))
                        enqueueReady(sub);
                round_size_ = 0;
                return did;
            }

            SubscriberBase* const sub = std::exchange(round_[i], nullptr);
            if (!sub)
                continue; // gone since it was taken (see drop())
            onReady(sub);
            did = true;
            servicePending();
        }
        round_size_ = 0;

        return (mayRunCallback() && runHeld()) || did;
    }

    SubscriberBase* ExecutorCore::waitForWork(Clock::time_point deadline)
    {
        const auto due = nextDue();
        if (due < deadline)
            deadline = due;
        if (deadline == Clock::time_point::max())
            return waitOneReady();
        const auto now = Clock::now();
        return waitOneReady(deadline > now ? std::chrono::ceil<std::chrono::microseconds>(deadline - now)
                                           : std::chrono::microseconds{0});
    }

    SubscriberBase* ExecutorCore::waitOneReady(std::chrono::microseconds timeout)
    {
        // A while in user space first: work that comes soon is taken without
        // the cost of going to sleep and being woken.  How long adapts (spin_).
        const uint32_t spins = spin_.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < spins; ++i)
        {
            if (doorbell_.tryWait())
            {
                if (spins < kSpinIterations)
                    spin_.store(std::min(spins * 2, kSpinIterations), std::memory_order_relaxed);
                return takeReady();
            }
            detail::cpuRelax();
        }
        if (spins > 0)
            spin_.store(spins / 2, std::memory_order_relaxed);

        const auto slept_from = std::chrono::steady_clock::now();
        if (timeout.count() < 0)
            doorbell_.wait();
        else if (!doorbell_.wait(timeout.count()))
            return nullptr;
        // Woken soon after: work is coming faster than sleeping pays.
        if (std::chrono::steady_clock::now() - slept_from < kShortSleep &&
            spin_.load(std::memory_order_relaxed) < kFirstSpin)
            spin_.store(kFirstSpin, std::memory_order_relaxed);
        return takeReady();
    }

    bool ExecutorCore::holdsShutDownNode()
    {
        std::lock_guard<std::mutex> lock(nodes_mutex_);
        for (Node* node : nodes_.values())
            if (!node->domain().ok())
                return true;
        return false;
    }

    void ExecutorCore::stop()
    {
        // The first one rings: the running thread looks, and takes it off.
        if (!stop_requested_.exchange(true, std::memory_order_acq_rel))
            wakeup();
    }

    void ExecutorCore::start()
    {
        std::lock_guard<std::mutex> lock(thread_mutex_);
        if (thread_.joinable())
        {
            if (thread_.get_id() == std::this_thread::get_id())
            {
                // A callback on that thread: it is spinning.  A stop() before
                // this start() is called off.
                stop_requested_.store(false, std::memory_order_release);
                return;
            }
            if (thread_spinning_.load(std::memory_order_acquire) && !stop_requested_.load(std::memory_order_acquire))
                return;     // it is running
            thread_.join(); // ended, or ending after stop(): collected before the next one starts
        }

        // A stop() before now was meant for a spin() that has ended: this one
        // begins afresh.  One after now stops it, begun or not.
        stop_requested_.store(false, std::memory_order_release);
        thread_spinning_.store(true, std::memory_order_relaxed);
        thread_ = std::thread([this]
        {
            // The stop() is left for start() to look at until the thread has
            // said it is done; start() then waits for it instead of taking it
            // for still running.
            const bool stopped = runUntilStopped(/*consume=*/false);
            thread_spinning_.store(false, std::memory_order_release);
            if (stopped)
                stop_requested_.store(false, std::memory_order_release);
        });
    }

    void ExecutorCore::join()
    {
        // Taken out under the lock and joined outside it: a callback on that
        // very thread may call start() or join() meanwhile.
        std::thread thread;
        {
            std::lock_guard<std::mutex> lock(thread_mutex_);
            if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id())
                thread = std::move(thread_);
        }
        if (thread.joinable())
            thread.join();
    }

    void ExecutorCore::shutdown()
    {
        stop();
        join();

        // Whoever else runs the executor leaves first.  (Not when we are one
        // of them — an executor destroyed from its own callback — which
        // cannot be waited for and is not supported.)
        if (!runningHere())
        {
            detail::lifetimeEvents().waitUntil([this] { return enter(); });
            leave();
        }

        // The nodes are let go of here, while the derived class is whole:
        // until then their publishers may give back numbers (skipSeq()) and
        // their subscribers be stopped (purge()) — the derived class's.
        std::vector<Node*> nodes;
        {
            std::lock_guard<std::mutex> lock(nodes_mutex_);
            nodes = nodes_.values();
            for (auto* node : nodes)
                nodes_.erase(detail::implOf(*node).executorPlace().id);
        }
        for (auto* node : nodes)
            detach(*node);
    }



// ── Subscribers ──

    void ExecutorCore::release(SubscriberBase* sub)
    {
        atSafePoint([&] { drop(sub); });
    }

    void ExecutorCore::drop(SubscriberBase* sub)
    {
        // Taken for this round and not had its turn yet.
        for (size_t i = 0; i < round_size_; ++i)
            if (round_[i] == sub)
                round_[i] = nullptr;
        removeFromReadyQueue(sub);
        purge(sub);

        // Its producers are quiet, so the flag stood for the queue (or round)
        // entry just removed — unless this very thread is in the middle of
        // sub->take() (a callback stopping its own subscriber), which
        // clears it on the way out.
        if (sub != tl_taking)
            sub->ready_flag_.clear(std::memory_order_seq_cst);
    }

    void ExecutorCore::removeFromReadyQueue(SubscriberBase* sub)
    {
        std::vector<SubscriberBase*> others;
        SubscriberBase* queued = nullptr;
        while (ready_queue_.try_dequeue(queued))
        {
            if (queued && queued != sub)
                others.push_back(queued);
        }
        // The semaphore is left alone: it may now be one ahead, which costs
        // the running thread one look at an empty queue.
        for (auto* other : others)
            ready_queue_.enqueue(other);
    }

    size_t ExecutorCore::take(SubscriberBase* sub)
    {
        detail::TakeLimits how;
        // spin(): a bounded turn, for fairness.  spinOnce(): what the call
        // may still run.  spinSome(): whatever is queued as the turn begins.
        how.most  = call_ == Call::Spin ? kMaxPerTurn : callbacks_left_;
        how.until = until_;
        const size_t ran = takeOn(sub, how);
        ranCallbacks(ran);
        return ran;
    }

    size_t ExecutorCore::takeOn(SubscriberBase* sub, const detail::TakeLimits& how)
    {
        SubscriberBase* const outer = tl_taking;
        tl_taking = sub;
        const size_t ran = sub->take(how);
        tl_taking = outer;
        return ran;
    }

    size_t ExecutorCore::drain(SubscriberBase* sub, std::vector<ExecEntry>& out, size_t max_count)
    {
        return sub->drain(out, max_count);
    }


// ── Safe points ──

    void ExecutorCore::atSafePoint(const std::function<void()>& work)
    {
        const RunScope* inside = nullptr;
        for (auto* s = RunScope::current(); s && !inside; s = s->outer_)
            if (&s->exec_ == this)
                inside = s;

        if (inside && inside->as_ == RunScope::As::Spinner)
        {
            // A callback of ours is asking.  This thread is the executor, and
            // between two callbacks it holds no subscriber but, at most, the
            // one whose take() it is in and those of the round — which
            // drop() knows about.
            quiesce();
            work();
            resume();
            return;
        }

        Request request{&work};
        {
            std::lock_guard<std::mutex> lock(requests_mutex_);
            requests_.push_back(&request);
            requests_pending_.store(true, std::memory_order_seq_cst);
        }
        wakeup();                             // a running thread waiting for work
        detail::lifetimeEvents().notifyAll(); // a running thread waiting inside a callback (waitServing())

        // This thread may itself be running executors — this is one of their
        // callbacks — and the one that serves us may be waiting for one of
        // them (two callbacks asking each other's executor at once): what
        // they are asked meanwhile is done here.  A worker inside a callback
        // counts as waiting, so that whoever serves does not wait for it.
        ServingWait serving;
        progress_.notifyAll(); // a running thread waiting for its workers (quiesce(), serveUntil())

        auto done = [&]
        {
            std::lock_guard<std::mutex> lock(requests_mutex_);
            return request.done;
        };
        for (;;)
        {
            serving.serve();
            // Nobody running the executor?  Then nobody will come by to serve
            // it, and nobody is in the way: do it here.  Looked at after
            // announcing the wait: a thread that leaves afterwards notifies us,
            // and so does one that asks something of an executor of ours.
            auto& events = detail::lifetimeEvents();
            const auto key = events.prepareWait();
            if (done())
            {
                events.cancelWait();
                break;
            }
            if (enter())
            {
                events.cancelWait();
                runRequests();
                leave();
                continue;
            }
            if (serving.requestsPending())
            {
                events.cancelWait();
                continue;
            }
            events.wait(key);
        }
    }

    void ExecutorCore::runRequests()
    {
        std::vector<Request*> batch;
        {
            std::lock_guard<std::mutex> lock(requests_mutex_);
            batch.swap(requests_);
            requests_pending_.store(false, std::memory_order_seq_cst);
        }
        if (batch.empty())
            return;

        quiesce();
        for (auto* request : batch)
            (*request->work)();
        resume();

        {
            std::lock_guard<std::mutex> lock(requests_mutex_);
            for (auto* request : batch)
                request->done = true;
        }
        detail::lifetimeEvents().notifyAll();
    }

} // namespace lux::communication
