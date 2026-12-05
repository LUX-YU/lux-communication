#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>
#include <lux/communication/detail/ExecEntry.hpp>

namespace lux::communication
{
    /// Diagnostic statistics for ReorderBuffer performance monitoring.
    struct ReorderBufferStats
    {
        uint64_t in_window   = 0; // Successful ring insertions
        uint64_t beyond_window       = 0; // Entries beyond the ring's window (kept aside)
        uint64_t max_ahead    = 0; // Max observed (seq - next_seq)
        uint64_t dropped_behind = 0; // Entries discarded (seq < next_seq)
    };

    /// Ring buffer for reordering execution entries by sequence number.
    /// O(1) average insert/lookup when out-of-order window is bounded.
    class ReorderRing
    {
    public:
        /// @p cap_pow2: a power of 2.
        explicit ReorderRing(size_t cap_pow2)
            : cap_(cap_pow2), mask_(cap_pow2 - 1), slots_(cap_pow2), pending_count_(0)
        {
        }

        /// Try to put an entry into the ring buffer.
        /// Checks for room and puts in one step.
        /// @param e The entry to insert (will be moved if successful)
        /// @param next_seq The current expected next sequence number
        /// @return true if successfully inserted or discarded (too old),
        ///         false if needs fallback (too far ahead or collision)
        bool tryPut(ExecEntry&& e, uint64_t next_seq)
        {
            const uint64_t seq = e.seq;

            // Too old: discard silently (shouldn't happen normally)
            if (seq < next_seq)
            {
                return true;
            }

            // Too far ahead: exceeds window, ring can't hold it
            if (seq - next_seq >= cap_)
            {
                return false;
            }

            auto& slot = slots_[static_cast<size_t>(seq) & mask_];
            if (slot.seq == 0)
            {
                slot = std::move(e);
                ++pending_count_;
                return true;
            }

            // Same seq (duplicate) - overwrite
            if (slot.seq == seq)
            {
                slot = std::move(e);
                return true;
            }

            // Collision: cap not enough or out-of-order span too large
            return false;
        }

        /// Get entry at specific sequence number.
        /// @return Pointer to entry if exists, nullptr otherwise
        ExecEntry* get(uint64_t seq)
        {
            auto& slot = slots_[static_cast<size_t>(seq) & mask_];
            if (slot.seq != 0 && slot.seq == seq)
            {
                return &slot;
            }
            return nullptr;
        }

        /// Erase entry at specific sequence number.
        void erase(uint64_t seq)
        {
            auto& slot = slots_[static_cast<size_t>(seq) & mask_];
            if (slot.seq != 0 && slot.seq == seq)
            {
                slot = ExecEntry{}; // empty again (seq 0), and the message let go of
                --pending_count_;
            }
        }

        /// Remove every entry @p doomed says yes to; @p removed gets
        /// the sequence number of each.
        template <typename Pred, typename Removed>
        void eraseIf(Pred&& doomed, Removed&& removed)
        {
            for (auto& slot : slots_)
            {
                if (slot.seq != 0 && doomed(slot))
                {
                    removed(slot.seq);
                    slot = ExecEntry{};
                    --pending_count_;
                }
            }
        }

        size_t pendingCount() const { return pending_count_; }

    private:
        /// A slot is an entry; one whose seq is 0 is empty (numbers start at 1).
        using Slot = ExecEntry;

        size_t cap_;
        size_t mask_;
        std::vector<Slot> slots_;
        size_t pending_count_;
    };

    /// Reorder buffer: a ring for entries near the next number, O(1)
    /// insert and pop, plus a heap for the few that arrive further
    /// ahead than the ring reaches.
    ///
    /// Adaptive drain throttling in the executor (SeqOrderedCore) keeps ordinary
    /// traffic inside the ring.  What lands in the heap is the newest
    /// message of a subscriber (all a KeepLast one has) while another
    /// subscriber's backlog is still being worked through.
    class ReorderBuffer
    {
    public:
        /// The ring holds what the executor's throttle lets ahead of the next
        /// number (SeqOrderedCore::kMaxWindow, and a turn per subscriber);
        /// what lies further ahead waits in the heap.
        explicit ReorderBuffer(size_t ring_cap_pow2 = 1024)
            : ring_(ring_cap_pow2), next_seq_(1)
        {
        }

        /// Insert an entry into the reorder buffer.
        void put(ExecEntry&& e)
        {
            uint64_t seq = e.seq;

            if (seq < next_seq_)
            {
                ++stats_.dropped_behind;
                return;
            }

            // Track max window for diagnostics
            uint64_t window = seq - next_seq_;
            if (window > stats_.max_ahead)
                stats_.max_ahead = window;

            // tryPut() leaves the entry alone unless it takes it.
            if (ring_.tryPut(std::move(e), next_seq_))
            {
                ++stats_.in_window;
                return;
            }

            // Further ahead than the ring reaches: keep it until its turn.
            far_.push_back(std::move(e));
            std::push_heap(far_.begin(), far_.end(), later);
            ++stats_.beyond_window;
        }

        /// Try to pop the next expected entry.
        /// @param out Output entry
        /// @return true if found and popped, false if next_seq not available
        bool tryPopNext(ExecEntry& out)
        {
            if (auto* p = ring_.get(next_seq_))
            {
                out = std::move(*p);
                ring_.erase(next_seq_);
                ++next_seq_;
                return true;
            }
            if (!far_.empty() && far_.front().seq == next_seq_)
            {
                std::pop_heap(far_.begin(), far_.end(), later);
                out = std::move(far_.back());
                far_.pop_back();
                ++next_seq_;
                return true;
            }
            return false;
        }

        /// Get the next expected sequence number.
        uint64_t nextSeq() const { return next_seq_; }

        /// Move on to @p seq without waiting for the numbers before it:
        /// the caller knows they will never arrive.
        void setNextSeq(uint64_t seq) { next_seq_ = seq; }

        /// Remove every entry @p doomed says yes to; @p removed gets
        /// the sequence number of each.  The numbers are not skipped
        /// here: the buffer still waits for them until told otherwise.
        template <typename Pred, typename Removed>
        void eraseIf(Pred&& doomed, Removed&& removed)
        {
            ring_.eraseIf(doomed, removed);
            const auto kept = std::remove_if(far_.begin(), far_.end(),
                                             [&](const ExecEntry& e)
                                             {
                                                 if (!doomed(e))
                                                     return false;
                                                 removed(e.seq);
                                                 return true;
                                             });
            far_.erase(kept, far_.end());
            std::make_heap(far_.begin(), far_.end(), later);
        }

        size_t heldCount() const { return ring_.pendingCount() + far_.size(); }

        /// Get diagnostic statistics.
        const ReorderBufferStats& stats() const { return stats_; }

        /// Reset diagnostic statistics.
        void resetStats() { stats_ = ReorderBufferStats{}; }

    private:
        /// Heap order for far_: the lowest number on top.
        static bool later(const ExecEntry& a, const ExecEntry& b) { return a.seq > b.seq; }

        ReorderRing ring_;
        std::vector<ExecEntry> far_; // entries at or beyond next_seq_ + ring capacity when they came
        uint64_t next_seq_;
        ReorderBufferStats stats_;
    };
} // namespace lux::communication
