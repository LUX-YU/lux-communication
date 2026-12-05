#pragma once
/// ExecutorCore — the executors' machinery: the loop, the ready queue, the
/// requests other threads make of the running thread, and what the kinds of
/// executor (the classes derived from it, in executor/*Core.hpp) fill in.
/// The classes a user sees (ExecutorBase and the four executors, in include/)
/// each hold one and forward to it.

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include <lux/communication/CallbackGroup.hpp>
#include <lux/communication/detail/EventCount.hpp>
#include <lux/communication/detail/ExecEntry.hpp>
#include <lux/communication/detail/Queue.hpp>
#include <lux/communication/detail/TakeLimits.hpp>
#include <lux/communication/visibility.h>
#include <lux/cxx/container/SparseSet.hpp>

namespace lux::communication
{
    class Node;
    class CallbackGroup;
    class SubscriberBase;

    /// Runs the callbacks of the subscribers of the nodes added to it.
    ///
    /// The calls that have a counterpart in rclcpp's Executor behave as it
    /// does: spin(), spinOnce() (one callback), spinSome() (what is ready
    /// now), spinAll() (until nothing is), addNode() (a node has one
    /// executor).  Where rclcpp throws, these return without doing anything.
    ///
    /// The loop is this class's: in rounds, each subscriber that has
    /// messages gets one turn per round, and between two turns the executor
    /// does what other threads asked of it and looks whether it was stopped.
    /// The derived classes say what a turn is (onReady()) and what they run
    /// of what they hold (runHeld()): the order, and on which threads.
    ///
    /// One thread at a time runs an executor: spin(), spinSome() and
    /// spinAll() return at once while another thread is in one of them, and
    /// when called from one of the executor's own callbacks; spinOnce()
    /// waits for the other thread to leave (at most its timeout).
    class LUX_COMMUNICATION_PUBLIC ExecutorCore
    {
        friend class SubscriberBase; // allocateSeq(), skipSeq(), release(), waitServing()
        friend class CallbackGroup;  // enqueueReady()

    public:
        ExecutorCore();

        /// Stops, waits for every thread that is still running the executor
        /// (the one of start(), and any other inside spin(), spinSome() or
        /// spinOnce()), then lets go of the nodes it still has, as
        /// removeNode() does.  Not from one of its own callbacks.
        virtual ~ExecutorCore();

        ExecutorCore(const ExecutorCore&)            = delete;
        ExecutorCore& operator=(const ExecutorCore&) = delete;

        /// Take over the node's subscribers, including whatever is already
        /// queued in them.  A node has one executor at a time (as in rclcpp,
        /// which throws): false, and nothing changes, when it has another —
        /// removeNode() it there first.  True when it is this one's now.
        bool addNode(Node& node);

        /// On return this executor holds no reference to the node or its
        /// subscribers and is not running their callbacks.  Messages still
        /// queued in the subscribers stay there for the next executor; those
        /// this one had taken but not yet delivered are dropped.
        void removeNode(Node& node);

        /// Run callbacks on the calling thread until stop() — or the
        /// shutdown of the domain of one of its nodes (Domain::shutdown(),
        /// lux::communication::shutdown()), after which it returns at once.
        void spin();

        /// Wait until a callback is due — at most @p timeout, for ever when
        /// it is negative — and run that one callback (rclcpp's spin_once()).
        ///
        ///     while (running) { exec.spinOnce(10ms); ... }
        ///
        /// While another thread runs the executor, waits (at most @p timeout)
        /// for it to leave.
        void spinOnce(std::chrono::nanoseconds timeout = std::chrono::nanoseconds{-1});

        /// Run the work that is ready now, and return; never waits.  What
        /// comes while it runs — a callback publishing, say — is left for the
        /// next call (rclcpp's spin_some()).  Looks before each callback
        /// whether @p max_duration has passed; 0 = no limit.
        void spinSome(std::chrono::nanoseconds max_duration = std::chrono::nanoseconds{0});

        /// spinSome() again and again, until one finds nothing to run or
        /// @p max_duration has passed (rclcpp's spin_all()); 0 = no limit.
        /// A negative duration runs nothing.
        void spinAll(std::chrono::nanoseconds max_duration);

        /// Run spin() on a thread of the executor's own, which the executor
        /// also collects: no thread to create, stop and join by hand.
        /// Returns at once; does nothing while that thread is spinning.
        ///
        ///     comm::SingleThreadedExecutor exec;
        ///     exec.addNode(node);
        ///     exec.start();
        ///     ...                // callbacks run on the executor's thread
        ///                        // the destructor stops and joins it
        void start();

        /// Make spin() return: the one under way, or — when none is — the
        /// next one, at once.  So a stop() that comes before the spin() it
        /// is meant for has begun is not lost:
        ///
        ///     std::thread t([&] { exec.spin(); });
        ///     exec.stop();       // whether or not t is in spin() yet
        ///     t.join();
        ///
        /// start() begins afresh: a stop() before it does not stop its thread.
        /// Does not wait; callable from any thread and from callbacks.
        /// spinOnce(), spinSome() and spinAll() do not look at it (they
        /// return by themselves).  (rclcpp's cancel() is lost when no spin()
        /// is under way; this is not.)
        void stop();

        /// Wait until the thread of start() has left spin() — which it does
        /// after stop().  Returns at once when there is no such thread, or
        /// when called from it.
        void join();

        /// A round gives a turn to at most this many subscribers.
        static constexpr size_t kMaxReadyPerRound = 64;

        /// The most callbacks one turn of spin() runs.  With publishers
        /// outpacing the executor a queue never runs empty; the executor must
        /// get back to its other subscribers all the same, and to whoever
        /// asks it to stop one.  What is left is taken on the next turn.
        static constexpr size_t kMaxPerTurn = 1024;

    protected:
        // ── For the derived executors ──

        /// stop(), wait until no thread is running the executor any more,
        /// then let go of the nodes (as removeNode()).  The first thing a
        /// derived destructor does: those threads are inside the derived
        /// class's hooks, and the nodes' publishers and subscribers call some
        /// of them (skipSeq(), purge()) until they are let go of.
        void shutdown();

        /// A subscriber's turn.  It was taken off the ready queue: its ready
        /// flag is set, so nothing else will schedule it until it is drained.
        /// Drain it now (take(), drain() — each clears the flag and queues
        /// the subscriber again when messages remain), or hand it to a thread
        /// that will (only within spin(): see inSpin()).
        virtual void onReady(SubscriberBase* sub) = 0;

        /// After the turns of a round: run what the executor holds and is
        /// due now — as long as mayRunCallback() — counting each with
        /// ranCallbacks().  Returns whether it ran anything.
        virtual bool runHeld() { return false; }

        /// A pass of spinSome() / spinAll() begins: the subscribers ready now
        /// are about to have a turn each.
        virtual void beginPass() {}

        /// Every subscriber that was ready when the pass began has had its
        /// turn: whether those queued again have another within the same
        /// pass.  For an executor whose turns are bounded even then
        /// (SeqOrderedExecutor), as long as it has not yet delivered what was
        /// queued before the pass began.
        virtual bool passUnfinished() { return false; }

        /// The number the next message queued for one of this executor's
        /// subscribers will get (see allocateSeq()).
        uint64_t seqIssued() const { return exec_seq_.load(std::memory_order_acquire); }

        /// When something it holds falls due by the clock alone, with no
        /// message to wake it (TimeOrderedExecutor): the loop does not sleep
        /// past it.  max() = never.
        virtual std::chrono::steady_clock::time_point nextDue() const
        {
            return std::chrono::steady_clock::time_point::max();
        }

        /// spin() is over: wait for what it handed to other threads, with
        /// serveUntil().  Called while this thread still runs the executor,
        /// so that the destructor waits for it too.
        virtual void afterSpin() {}

        /// On the thread running the executor: wait until @p done() holds,
        /// doing what other threads ask of the executor meanwhile (a worker
        /// may be waiting for that).  Whoever makes done() true notifies
        /// progress_, as a request does.
        template <typename Done>
        void serveUntil(Done&& done)
        {
            for (;;)
            {
                servicePending();
                if (done())
                    return;
                const auto key = progress_.prepareWait();
                if (done() || requests_pending_.load(std::memory_order_seq_cst))
                {
                    progress_.cancelWait();
                    continue;
                }
                progress_.wait(key);
            }
        }

        /// Give back a sequence number whose message was dropped (KeepLast,
        /// Lifespan, a stopped subscriber) and will never be handed over.
        /// Every dropped number is reported, or an executor that delivers in
        /// sequence order would wait for it forever; the others ignore it.
        ///
        /// Called from any thread.  Does not wake the executor: the caller
        /// follows it with the notification of a new message, or with release().
        virtual void skipSeq(uint64_t /*seq*/) {}

        /// The same for many numbers at once — what a subscriber that is
        /// stopped with a long queue has to report.
        virtual void skipSeqs(std::span<const uint64_t> seqs)
        {
            for (const uint64_t seq : seqs)
                skipSeq(seq);
        }

        /// Drop whatever this executor keeps of @p sub besides the ready
        /// queue: entries taken from it and not delivered yet.  Runs on the
        /// spinning thread, or while nobody spins.
        virtual void purge(SubscriberBase* /*sub*/) {}

        /// Before the running thread does what other threads asked for: wait
        /// until no other thread of this executor is inside a subscriber, and
        /// let none in until resume().  Only an executor with worker threads
        /// has any.  Workers waiting for a request (workerWaiting()) are not
        /// waited for.
        virtual void quiesce() {}

        /// After it: let them in again.
        virtual void resume() {}

        /// A worker of this executor (a thread in one of its callbacks,
        /// RunScope::As::Worker) starts (true) or ends (false) a wait for a
        /// request to be served — which quiesce() must not wait for.  Its
        /// callback goes on after the wait; it may be held up until resume().
        virtual void workerWaiting(bool /*waiting*/) {}

        /// Held by a thread for as long as it runs this executor (spin(),
        /// spinSome(), spinOnce(): a Spinner) or one of its callbacks on a
        /// thread of its own (a Worker).  Other threads can then tell whether
        /// anybody does, and a callback can tell that it is running inside.
        class LUX_COMMUNICATION_PUBLIC RunScope
        {
        public:
            enum class As { Spinner, Worker };

            /// A Spinner has entered the executor already (see enter()); the
            /// scope leaves it on the way out.
            explicit RunScope(ExecutorCore& exec, As as = As::Spinner);
            ~RunScope();

            RunScope(const RunScope&)            = delete;
            RunScope& operator=(const RunScope&) = delete;

        private:
            friend class ExecutorCore;

            /// The scopes of the calling thread, innermost first (a callback
            /// may run another executor).
            static RunScope*& current();

            ExecutorCore& exec_;
            As            as_;
            RunScope*     outer_; // what this thread was running before
        };

        /// The subscriber's side of the bargain, for executors (which are not
        /// its friends; this class is).
        ///
        /// take(): a turn on the thread running the executor, within what
        /// the call under way may still run (spinOnce(): one callback;
        /// spinSome(): what is queued; its time limit), counted.
        size_t take(SubscriberBase* sub);
        /// A turn on another thread (a worker), with limits of its own.
        /// Both remember that this thread is inside it: a callback may stop
        /// its own subscriber.
        static size_t takeOn(SubscriberBase* sub, const detail::TakeLimits& how);
        static size_t drain(SubscriberBase* sub, std::vector<ExecEntry>& out, size_t max_count);

        /// Within spin(), not spinOnce() / spinSome() / spinAll(): only then
        /// may callbacks be handed to other threads (the others run them on
        /// the calling thread, as rclcpp's do).
        bool inSpin() const { return call_ == Call::Spin; }

        /// Whether the call under way may run another callback: spinOnce()
        /// runs one, spinSome() / spinAll() stop when their time is up.
        bool mayRunCallback() const
        {
            return callbacks_left_ > 0 &&
                   (until_ == std::chrono::steady_clock::time_point::max() ||
                    std::chrono::steady_clock::now() < until_);
        }
        void ranCallbacks(size_t n) { callbacks_left_ -= n < callbacks_left_ ? n : callbacks_left_; }

        /// Whether the call under way takes everything that is ready
        /// (spinSome(), spinAll()), rather than turns bounded for fairness.
        bool takingAllReady() const { return call_ == Call::Some; }

        /// Make the running thread look around once: something it holds may
        /// fall due sooner than it thought (a changed time offset).  Any thread.
        void lookAgain() { wakeup(); }

        /// Notified whenever a wait of an executor's own may be over: a
        /// worker finished a callback, a request was posted, or a worker
        /// started waiting for one.
        detail::EventCount progress_;

    private:
        // ── The loop ──

        enum class Call
        {
            None,
            Spin, ///< spin()
            Once, ///< spinOnce()
            Some, ///< spinSome(), spinAll()
        };

        /// spin(): rounds, sleeping between them while there is nothing to
        /// do, until stop().  Returns whether a stop() ended it; @p consume
        /// says whether to take that stop() off (the thread of start()
        /// leaves it to start()).
        bool runUntilStopped(bool consume);

        /// spinOnce().
        void runOnce(std::chrono::nanoseconds timeout);

        /// spinSome() (@p again false) and spinAll().
        void runReady(std::chrono::nanoseconds max_duration, bool again);

        /// One pass of spinSome(): a turn for each subscriber that is ready
        /// now.  Returns whether it ran a callback.
        bool passOverReady();

        /// One round: what other threads asked for, then a turn for each
        /// subscriber with messages (@p first, taken by a wait, and up to
        /// @p most of those now on the ready queue), then runHeld().  Hands
        /// the remaining turns back when the call is cut short (stop() in
        /// spin(), its callbacks or time used up in the others).  @p taken:
        /// how many subscribers it took.  Returns whether it did anything.
        bool round(SubscriberBase* first, size_t most, size_t* taken = nullptr);

        /// Whether the call under way is to stop giving turns.
        bool cutShort() const
        {
            if (call_ == Call::Spin)
                return stop_requested_.load(std::memory_order_relaxed);
            return !mayRunCallback();
        }

        /// The wait for the next ready subscriber, as long as nothing held
        /// falls due first and @p deadline (max = none) has not come.
        SubscriberBase* waitForWork(std::chrono::steady_clock::time_point deadline);

        /// The call under way and its limits; the running thread's alone.
        Call                                  call_           = Call::None;
        size_t                                callbacks_left_ = 0;
        std::chrono::steady_clock::time_point until_          = std::chrono::steady_clock::time_point::max();

        /// The calling thread becomes the one running the executor, if
        /// nobody is.  Also taken by a thread that wants to act in their
        /// absence (atSafePoint(), shutdown()).
        bool enter()
        {
            bool expected = false;
            return active_.compare_exchange_strong(expected, true, std::memory_order_acquire,
                                                   std::memory_order_relaxed);
        }
        void leave();

        /// Whether this thread is running the executor, or one of its
        /// callbacks: then it may not run it again.
        bool runningHere() const;

        /// Call wherever the running thread holds no subscriber but those it
        /// has told drop() about: between two turns.  Does what other threads
        /// have asked for (stopping a subscriber, removing a node); costs one
        /// load when there is nothing.
        void servicePending()
        {
            if (requests_pending_.load(std::memory_order_relaxed)) [[unlikely]]
                runRequests();
        }

        /// The subscribers of the round under way (see round()); drop()
        /// clears one that goes away meanwhile.
        SubscriberBase* round_[kMaxReadyPerRound]{};
        size_t          round_size_ = 0;

        /// A thread runs the executor (see enter()).
        std::atomic<bool> active_{false};
        /// stop() was called and no spin() has returned for it yet.
        std::atomic<bool> stop_requested_{false};

        // ── The ready queue ──
        //
        // A subscriber with messages is put on it once (CallbackGroup::notify())
        // and rings the doorbell: one token per entry, and one per wakeup().
        // A thread that finds the doorbell rung looks at the queue, so neither
        // an entry nor a wakeup is slept through.  Tokens may run ahead of the
        // entries (a wakeup, an entry taken off by removeFromReadyQueue()), never
        // behind them; running ahead costs one look at an empty queue.

        using ReadyQueue = moodycamel::ConcurrentQueue<SubscriberBase*>;

        ReadyQueue                       ready_queue_;
        moodycamel::LightweightSemaphore doorbell_{0, /*maxSpins=*/0}; // waitOneReady() spins itself

        /// How long a thread looks for work in user space before it sleeps:
        /// at most 4096 cpuRelax() — some 160 µs on recent x86 (_mm_pause
        /// ~40 ns), less elsewhere.  How long it actually looks adapts
        /// (spin_): doubled when looking found work, halved when it did not,
        /// and started again (kFirstSpin) when a thread is woken soon after
        /// it went to sleep — so that work arriving faster than a sleep and a
        /// wake-up is taken without them, and work arriving seldom (a 1 kHz
        /// timer) is not waited for in vain each time.
        static constexpr uint32_t kSpinIterations = 4096;
        static constexpr uint32_t kFirstSpin = 512;
        /// A sleep this short means looking a while longer would have found the work.
        static constexpr std::chrono::microseconds kShortSleep{100};
        std::atomic<uint32_t> spin_{kSpinIterations}; ///< shared by the threads running the executor; a hint

        /// The next subscriber with messages, if there is one.  Never waits.
        bool tryTakeReady(SubscriberBase*& sub)
        {
            if (!ready_queue_.try_dequeue(sub))
                return false;
            (void)doorbell_.tryWait(); // its token, if it has rung already
            return true;
        }

        /// Wait until the doorbell rings, at most @p timeout (forever when
        /// negative), and take the next subscriber with messages.  Null when
        /// the doorbell rang for something else (wakeup(), stop(), a
        /// request) or the time is up: the caller looks around.
        SubscriberBase* waitOneReady(std::chrono::microseconds timeout = std::chrono::microseconds{-1});

        SubscriberBase* takeReady()
        {
            SubscriberBase* sub = nullptr;
            ready_queue_.try_dequeue(sub);
            return sub;
        }

        // ── For subscribers and callback groups ──

        /// A subscriber has messages (CallbackGroup::notify()).
        void enqueueReady(SubscriberBase* sub)
        {
            ready_queue_.enqueue(sub);
            doorbell_.signal(); // a system call only when the executor sleeps
        }

        /// The next number in this executor's delivery order.  Each executor
        /// counts for itself, so that one delivering in sequence order never
        /// waits for a number that went to a subscriber of another.
        uint64_t allocateSeq() { return exec_seq_.fetch_add(1, std::memory_order_relaxed); }

        /// @p sub is going away for good (SubscriberBase::stop()): on return
        /// this executor holds no reference to it and is not in its callback.
        void release(SubscriberBase* sub);

        /// Wait until @p done() holds, from any thread — also from inside a
        /// callback.  What it waits for may itself be waiting for an executor
        /// this thread is running (to stop a subscriber, to give up a node),
        /// so those go on serving such requests in the meantime.  Whoever
        /// makes done() true notifies detail::lifetimeEvents(), as a request
        /// to an executor does.
        ///
        /// Outside a callback it is a plain wait.
        template <typename Done>
        static void waitServing(Done&& done)
        {
            auto&       events = detail::lifetimeEvents();
            ServingWait serving;
            for (;;)
            {
                serving.serve();
                if (done())
                    return;
                const auto key = events.prepareWait();
                if (done() || serving.requestsPending())
                {
                    events.cancelWait();
                    continue;
                }
                events.wait(key);
            }
        }

        /// For waitServing(): while it exists, the workers of the executors
        /// this thread runs count it as waiting (see quiesce()).
        class LUX_COMMUNICATION_PUBLIC ServingWait
        {
        public:
            ServingWait();
            ~ServingWait();
            ServingWait(const ServingWait&)            = delete;
            ServingWait& operator=(const ServingWait&) = delete;

            /// Do what those executors have been asked to.
            void serve();
            /// Whether one of them has been asked something since.
            bool requestsPending() const;
        };

        // ── Requests from other threads ──

        struct Request
        {
            const std::function<void()>* work;
            bool done = false; // guarded by requests_mutex_
        };

        /// Run @p work where this executor holds no subscriber but those
        /// in its ready queue, its round and its buffers: on the running
        /// thread between two turns, or right here when nobody runs it or the
        /// caller is that thread (inside a callback).  Returns when it has run.
        void atSafePoint(const std::function<void()>& work);
        void runRequests();

        /// Forget @p sub.  At a safe point, with its producers quiet.
        void drop(SubscriberBase* sub);
        void removeFromReadyQueue(SubscriberBase* sub);

        /// The common part of removeNode() and the destructor.
        void detach(Node& node);

        /// Whether one of the nodes is in a domain that was shut down: then
        /// spin() does not run (Domain::shutdown()).
        bool holdsShutDownNode();

        /// Make the running thread look around once.
        void wakeup() { doorbell_.signal(); }

        /// For ServingWait: the executors the calling thread is running.
        static void countWaitingWorker(int delta);
        static void serveFromCallback();

        using NodeList = lux::cxx::AutoSparseSet<Node*>;

        NodeList   nodes_;
        std::mutex nodes_mutex_;

        std::atomic<uint64_t> exec_seq_{1};

        /// The thread of start(), and whether it is still in its spin().
        std::mutex        thread_mutex_;
        std::thread       thread_;
        std::atomic<bool> thread_spinning_{false};

        std::mutex            requests_mutex_;
        std::vector<Request*> requests_;
        std::atomic<bool>     requests_pending_{false};
        // Posting a request, finishing requests and a running thread leaving
        // all notify detail::lifetimeEvents(): the one who asked may be
        // waiting to do them itself, and a thread in waitServing() to serve
        // them.  (Not an EventCount of the executor's own: the last thread to
        // leave is what lets its destructor go on.)
    };
} // namespace lux::communication
