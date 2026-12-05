#pragma once
/// SeqOrderedCore — what SeqOrderedExecutor (the public class) runs on.

#include <unordered_map>

#include <lux/communication/ExecutorCore.hpp>
#include <lux/communication/detail/ReorderBuffer.hpp>
#include <lux/communication/detail/SeqSet.hpp>

namespace lux::communication
{
    /// Runs callbacks in the order their messages reached this executor, across
    /// all its subscribers: each message is numbered as it is queued for one of
    /// them (in the executor's own count), and delivered in that order.  Within
    /// the process that is the order they were published in; messages from
    /// other processes take their place as they arrive.
    ///
    /// In each round of the executor's loop every subscriber with messages
    /// hands over a few (a turn: at most kMaxDrainPerSubscriber) into a
    /// reorder buffer, and then whatever is consecutive from the next number
    /// on runs.  A subscriber with messages left has its next turn in the
    /// next round, so the one holding the next number is never far off.
    ///
    /// - Ring buffer with O(1) insert/pop for reordering.
    /// - A subscriber far ahead of the next number hands over one message
    ///   per turn until the others catch up: the reorder window stays small.
    ///
    /// A message that is numbered and then dropped (KeepLast, Lifespan,
    /// a stopped subscriber) is reported through skipSeq(), and the
    /// executor steps over its number instead of waiting for it.
    class LUX_COMMUNICATION_PUBLIC SeqOrderedCore : public ExecutorCore
    {
    public:
        SeqOrderedCore();
        ~SeqOrderedCore() override;

        /// Get diagnostic statistics for performance monitoring.
        const ReorderBufferStats &stats() const { return buffer_.stats(); }

        /// Reset diagnostic statistics.
        void resetStats() { buffer_.resetStats(); }

        /// Get current pending size in reorder buffer.
        size_t heldCount() const { return buffer_.heldCount(); }

    protected:
        void skipSeq(uint64_t seq) override;
        void skipSeqs(std::span<const uint64_t> seqs) override;
        void onReady(SubscriberBase *sub) override;
        void beginPass() override;
        bool passUnfinished() override;
        bool runHeld() override;
        void purge(SubscriberBase *sub) override;

    private:
        /// Try to execute as many consecutive entries as possible.
        /// @return Number of entries executed
        size_t executeConsecutive();

        /// When the number the buffer is waiting for was dropped, move on
        /// to the first one after it that was not.
        /// @return true if the buffer now waits for a later number
        bool stepOverSkipped();

    private:
        // Items a subscriber hands over per turn.
        static constexpr size_t kMaxDrainPerSubscriber = 32;

        // Throttle: when a subscriber's last turn ended this far past the
        // next number, its turns hand over one item, so that the subscriber
        // holding the next number catches up.  Keeps the reorder window
        // bounded at roughly kMaxWindow + one turn per subscriber.
        static constexpr uint64_t kMaxWindow = 128;

        ReorderBuffer buffer_; // Ring buffer with O(1) reordering + fallback

        // Numbers reported through skipSeq() that the buffer has not reached
        // yet.  Written by whoever drops a message, consumed by the executor
        // thread; has_skipped_ lets the executor avoid the lock when (as
        // usual) there are none.
        std::mutex skipped_mutex_;
        SeqSet skipped_;
        std::atomic<bool> has_skipped_{false};

        // Reusable buffer for a turn (avoids an allocation per turn).
        std::vector<ExecEntry> drain_buffer_;

        // The number each subscriber's last turn ended at, for the throttle.
        std::unordered_map<SubscriberBase*, uint64_t> last_drained_;

        // A pass of spinSome() / spinAll(): it goes on until the buffer is
        // past pass_until_ (the first number handed out after it began), as
        // long as the buffer moves (pass_seen_: where it was last looked at).
        uint64_t pass_until_ = 0;
        uint64_t pass_seen_  = 0;
    };
} // namespace lux::communication
