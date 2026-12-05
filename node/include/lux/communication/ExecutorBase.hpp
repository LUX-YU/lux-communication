#pragma once

#include <chrono>
#include <memory>

#include <lux/communication/visibility.h>

namespace lux::communication
{
    class Node;
    class ExecutorCore;
    namespace detail { struct Access; }

    /// Runs the callbacks of the subscribers of the nodes added to it.
    ///
    /// The calls that have a counterpart in rclcpp's Executor behave as it
    /// does: spin(), spinOnce() (one callback), spinSome() (what is ready
    /// now), spinAll() (until nothing is), addNode() (a node has one
    /// executor).  Where rclcpp throws, these return without doing anything.
    ///
    /// One thread at a time runs an executor: spin(), spinSome() and
    /// spinAll() return at once while another thread is in one of them, and
    /// when called from one of the executor's own callbacks; spinOnce()
    /// waits for the other thread to leave (at most its timeout).
    ///
    /// This is what the four executors have in common (SingleThreadedExecutor,
    /// MultiThreadedExecutor, SeqOrderedExecutor, TimeOrderedExecutor); it is
    /// not for deriving executors of one's own from.
    class LUX_COMMUNICATION_PUBLIC ExecutorBase
    {
    public:
        /// Stops, waits for every thread that is still running the executor
        /// (the one of start(), and any other inside spin(), spinSome() or
        /// spinOnce()), then lets go of the nodes it still has, as
        /// removeNode() does.  Not from one of its own callbacks.
        virtual ~ExecutorBase();

        ExecutorBase(const ExecutorBase&)            = delete;
        ExecutorBase& operator=(const ExecutorBase&) = delete;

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

    protected:
        explicit ExecutorBase(std::unique_ptr<ExecutorCore> core);

        /// The executor's machinery: an incomplete type outside the library.
        ExecutorCore& core() const noexcept { return *core_; }

    private:
        friend struct detail::Access;
        std::unique_ptr<ExecutorCore> core_;
    };

    /// Gives a node to an executor for the life of this object: addNode() in
    /// the constructor, removeNode() in the destructor.
    ///
    /// A plain addNode() needs no such object — the node and the executor
    /// part by themselves when either is destroyed.  This is for lending a
    /// node to an executor for a stretch of code.  It refers to both, so it
    /// must not outlive either.
    class ScopedNode
    {
    public:
        ScopedNode(ExecutorBase& executor, Node& node) : executor_(executor), node_(node)
        {
            executor_.addNode(node_);
        }
        ~ScopedNode() { executor_.removeNode(node_); } // no effect if the node has moved on

        ScopedNode(const ScopedNode&)            = delete;
        ScopedNode& operator=(const ScopedNode&) = delete;

    private:
        ExecutorBase& executor_;
        Node&     node_;
    };
} // namespace lux::communication
