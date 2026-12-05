#pragma once

#include <cstddef>
#include <cstdint>

#include <lux/communication/ExecutorBase.hpp>

namespace lux::communication
{
    /// Runs callbacks in the order their messages reached this executor, across
    /// all its subscribers: each message is numbered as it is queued for one of
    /// them (in the executor's own count), and delivered in that order.  Within
    /// the process that is the order they were published in; messages from
    /// other processes take their place as they arrive.
    ///
    /// In each round of the executor's loop every subscriber with messages
    /// hands over a few (a turn: a bounded number) into a
    /// reorder buffer, and then whatever is consecutive from the next number
    /// on runs.  A subscriber with messages left has its next turn in the
    /// next round, so the one holding the next number is never far off.
    ///
    /// - Ring buffer with O(1) insert/pop for reordering.
    /// - A subscriber far ahead of the next number hands over one message
    ///   per turn until the others catch up: the reorder window stays small.
    ///
    /// A message that is numbered and then dropped (KeepLast, Lifespan,
    /// a stopped subscriber) is reported to the executor, which steps
    /// over its number instead of waiting for it.
    class LUX_COMMUNICATION_PUBLIC SeqOrderedExecutor final : public ExecutorBase
    {
    public:
        SeqOrderedExecutor();
        ~SeqOrderedExecutor() override;

        /// How the reordering has gone so far, for performance monitoring.
        /// The counters are the spinning thread's own: ask from the thread that
        /// runs the executor (a callback, between spinSome() calls), or once
        /// it has stopped — as for heldCount() and resetStats().
        struct Stats
        {
            uint64_t in_window   = 0; ///< entries that fitted the reorder ring
            uint64_t beyond_window       = 0; ///< entries beyond the ring's window (kept aside)
            uint64_t max_ahead    = 0; ///< the furthest an entry was ahead of the next number
            uint64_t dropped_behind = 0; ///< entries dropped for being behind the next number
        };
        Stats stats() const;
        void  resetStats();

        /// How many messages are held, waiting for the numbers before them.
        size_t heldCount() const;
    };
} // namespace lux::communication
