#pragma once
#include <lux/communication/detail/NoId.hpp>
/// SubscriberBase — everything about a subscriber that does not depend on the
/// message type: its place in the node, the callback group and the topic,
/// its dealings with the executor, and the whole path from publishers in
/// other processes and on other machines (discovery, shared memory, sockets).
/// Subscriber<T> adds the queue of messages and the callback on top.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <lux/communication/detail/ExecEntry.hpp>
#include <lux/communication/detail/FramePool.hpp>
#include <lux/communication/detail/TakeLimits.hpp>
#include <lux/communication/SubscriberOptions.hpp>
#include <lux/communication/TypeIdentity.hpp>
#include <lux/communication/codec/Codec.hpp>
#include <lux/communication/platform/PlatformDefs.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication
{
    class Node;
    class CallbackGroup;
    class ExecutorCore;
    class TopicBase;
    using TopicSptr = std::shared_ptr<TopicBase>;
    namespace detail { class Inbox; }

    class LUX_COMMUNICATION_PUBLIC SubscriberBase
    {
        friend class Node;
        friend class TopicBase;
        friend class CallbackGroup;
        friend class ExecutorCore;
        friend class detail::Inbox; // deliverShared(), noteLost()

    public:
        /// A handle may outlive its node and its callback group: they have
        /// stopped the subscriber by then, and nothing here reaches for them.
        virtual ~SubscriberBase();

        SubscriberBase(const SubscriberBase&)            = delete;
        SubscriberBase& operator=(const SubscriberBase&) = delete;

        /// Stop for good.  On return nothing reaches this subscriber any
        /// more, its callback is not running and will not run again, and
        /// its executor holds no reference to it — whether or not the
        /// executor is spinning and publishers are publishing meanwhile.
        /// Messages still queued are dropped.
        ///
        /// Called from the subscriber's own callback it cannot wait for
        /// that callback: the one in progress is then the last.  Not to
        /// be called from a content filter or from a callback running
        /// on the node's IO thread (deadline missed).
        void stop();

        const std::string& topicName() const { return topic_name_; }

        /// The callback group the subscriber was created in; null once that
        /// group is gone.
        const CallbackGroup* callbackGroup() const { return callback_group_; }

        /// How many messages from publishers in other processes did not
        /// arrive, as far as can be told: see SubscriberOptions::on_message_lost.
        /// Never goes down.
        uint64_t lostMessageCount() const noexcept { return lost_messages_.load(std::memory_order_relaxed); }

    protected:
        /// @p codecs: every encoding the message type has (see
        /// detail/Codecs.hpp); which of them the subscriber accepts
        /// is for @p opts to say.
        SubscriberBase(Node* node, CallbackGroup* group, TopicSptr topic,
                       const std::string& topic_name, detail::MessageType type,
                       std::vector<codec::Codec> codecs, const SubscriberOptions& opts);

        /// Become visible: to the node, the callback group, the publishers of
        /// this process, and those of other processes.  From then on other
        /// threads call into the subscriber, so this is the last thing a
        /// derived constructor does.
        void start();

        /// stop(), leave the node and the callback group, and wait for
        /// whoever is visiting this subscriber through one of them
        /// (Node::stop(), an executor taking or giving up the node, the
        /// group's destructor).  The one thing a derived destructor does, and
        /// it does it first: visitors call virtual functions, so they must be
        /// gone before any part of the object is.
        void retire();

        // ── What the typed part provides ──

        /// A message arrived from another process or machine, as @p size
        /// bytes that @p codec — one of those given to the constructor —
        /// reads, for @p members: the subscribers of this node on the topic
        /// that take it from that publisher, this one among them, all of the
        /// same message type.  Read once for all of them; what has to be kept
        /// until it is read is kept in @p frames.  Runs on the node's IO
        /// thread, called on one of the members.
        virtual void deliverShared(const codec::Codec& codec, const void* bytes, size_t size,
                                   std::span<SubscriberBase* const> members, detail::FramePool& frames) = 0;

        /// stop(): drop everything queued, giving its numbers back.
        virtual void discardQueued() = 0;

        using Take = detail::TakeLimits;

        /// The executor's turn: run the callback on what is queued, as @p how
        /// says; then, if messages remain, the subscriber asks for another
        /// turn.  Returns how many callbacks ran.
        virtual size_t take(const Take& how) = 0;

        /// Hand at most @p max_count queued messages to an executor that
        /// orders them (by number or by time) and runs them later; at most as
        /// many as were queued as the turn began.  Returns how many.
        virtual size_t drain(std::vector<ExecEntry>& out, size_t max_count) = 0;

        /// The node leaves @p numbered_by: give the numbers of the messages
        /// still queued back to it and keep the messages, unnumbered, for the
        /// next executor.
        virtual void unnumberQueued(ExecutorCore& numbered_by) = 0;

        // ── What the typed part uses ──

        bool stopped() const noexcept { return stopped_.load(std::memory_order_acquire); }

        /// The executor serving this subscriber, if any.
        ExecutorCore* executor() const noexcept;

        /// The next number in the executor's delivery order; 0 when there is
        /// no executor, and the message gets its number when one takes it.
        uint64_t nextSeq() const;

        /// A numbered message is dropped instead of delivered: give its
        /// number back, so that an executor delivering in sequence order does
        /// not wait for it.  Does not wake the executor.  (0: queued while no
        /// executor was attached, nobody waits for it.)
        void giveBackSeq(uint64_t seq) const;
        /// The same for many at once (none of them 0).
        void giveBackSeqs(std::span<const uint64_t> seqs) const;
        static void giveBackSeq(ExecutorCore& numbered_by, uint64_t seq);

        /// A message was queued: have the executor take it.
        void notifyReady()
        {
            // Order the caller's queue push before the flag test (pairs with
            // the fence in clearReady()).  Already set, as it is while the
            // executor has yet to come round: nothing to claim — see
            // CallbackGroup::Impl::notify().
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (ready_flag_.test(std::memory_order_relaxed))
                return;
            claimReady();
        }

        /// Clear the ready flag before the caller re-checks its queue.
        /// Pairs with the fence in CallbackGroup::notify (store-buffer
        /// pattern: consumer "clear flag; read queue" vs producer "push;
        /// test flag"). The seq_cst fence guarantees at least one side sees
        /// the other's write — either the producer re-enqueues the subscriber
        /// or the caller's re-check sees the new item. Release/acquire alone
        /// allows both to miss (store→load reordering), stranding a message
        /// until the next publish.
        void clearReady()
        {
            ready_flag_.clear(std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }

        /// A message arrived (by any path): the deadline starts over.
        void noteArrival() noexcept
        {
            if (!has_deadline_)
                return;
            last_arrival_ns_.store(platform::steadyNowNs(), std::memory_order_relaxed);
            deadline_fired_.store(false, std::memory_order_relaxed);
        }

    private:
        struct Remote; // discovery, and its place in the node's inbox for the topic

        /// notifyReady() found the flag clear: claim it and queue this
        /// subscriber on the executor.
        void claimReady();

        void pin() { pins_.fetch_add(1, std::memory_order_acq_rel); }
        void unpin();

        /// Wait until nobody is still delivering a message to this subscriber
        /// on the strength of what they saw before the call (the executor has
        /// been taken off the callback group, so whoever comes later finds
        /// none).
        void settleProducers();

        /// On the IO thread; returns when to look again (see PollFn).
        std::chrono::microseconds checkDeadline();

        /// @p n messages from another process did not arrive (see lostMessageCount()).
        /// On the IO thread.
        void noteLost(uint64_t n);


        Node*              node_;           ///< null once the node is gone
        CallbackGroup* callback_group_; ///< null once the group is gone
        TopicSptr          topic_;
        std::string        topic_name_;
        SubscriberOptions   opts_;

        size_t id_in_node_{detail::kNoId};
        size_t id_in_callback_group_{detail::kNoId};
        size_t id_in_topic_{detail::kNoId};

        alignas(64) std::atomic_flag ready_flag_ = ATOMIC_FLAG_INIT;

        std::atomic<uint32_t> pins_{0}; ///< visitors that hold this subscriber right now
        std::atomic<uint32_t> releasing_{0}; ///< stop() handing it back to an executor (settleProducers() waits)
        std::atomic<bool>     stopped_{false};
        std::atomic<bool>     stop_done_{false}; ///< the stop() that set stopped_ has finished

        // Deadline (qos.deadline > 0 and qos.on_deadline_missed to tell).
        bool                  has_deadline_ = false;
        std::atomic<uint64_t> last_arrival_ns_{0};
        std::atomic<bool>     deadline_fired_{false};
        uint64_t              deadline_poller_ = 0;

        std::atomic<uint64_t> lost_messages_{0}; ///< see lostMessageCount()

        std::unique_ptr<Remote> remote_; ///< null when the subscriber stays within this process

        /// Where the node's inbox keeps the bytes of messages from other
        /// processes until the executor reads them; held as long as this
        /// subscriber's queue may hold some.  (A member of the base: it goes
        /// after the derived class's queue.)
        std::shared_ptr<detail::FramePool> frames_;
    };
}
