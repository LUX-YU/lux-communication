#pragma once
/// TimeOrderedCore — what TimeOrderedExecutor (the public class) runs on.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <vector>

#include <lux/communication/ExecutorCore.hpp>

namespace lux::communication
{
    /// Runs callbacks in the order of their messages' times, each once the
    /// clock has passed its time by @p time_offset: the rule of ROS's
    /// message_filters::TimeSequencer (a message goes when
    /// `time + delay <= now`), for all the executor's subscribers together.
    ///
    /// - A message's time is its own (TimedMessage: the built-in stamped
    ///   messages, or a type with lux_message_time()) or, without one, the
    ///   clock's when the executor takes it from its subscriber.
    /// - The clock is the system clock unless one is given.  Stamp messages
    ///   with the same clock: one whose time is more than a day off it is
    ///   reported (DiagnosticCode::ClockMismatch) — it would go at once or
    ///   never.  To play a recording back, give the player's clock; when it
    ///   goes back (played again from the start) ordering starts afresh,
    ///   where TimeSequencer would drop everything until the old time.
    /// - A message older than one already delivered is dropped, as
    ///   TimeSequencer does — it came later than the offset allows — and
    ///   counted (lateMessageCount(); reported once, LateMessageDropped).
    /// - Held messages go when their time comes: no later message is
    ///   needed to move them on.
    class LUX_COMMUNICATION_PUBLIC TimeOrderedCore : public ExecutorCore
    {
    public:
        /// Now on the clock the messages' times are on.
        using Clock = std::function<std::chrono::nanoseconds()>;

        explicit TimeOrderedCore(std::chrono::nanoseconds time_offset = std::chrono::nanoseconds{0},
                                     Clock clock = {});
        ~TimeOrderedCore() override;

        /// From any thread, while it runs too; held messages go by the new
        /// offset from then on.  A negative one counts as 0.
        void setTimeOffset(std::chrono::nanoseconds offset);
        std::chrono::nanoseconds timeOffset() const;

        /// Messages dropped for being older than one already delivered.
        uint64_t lateMessageCount() const noexcept { return late_.load(std::memory_order_relaxed); }

    protected:
        void onReady(SubscriberBase* sub) override;
        bool runHeld() override;
        std::chrono::steady_clock::time_point nextDue() const override;
        void purge(SubscriberBase* sub) override;

    private:
        /// The clock's now, in nanoseconds.
        uint64_t now() const;
        /// The same, noting when the clock has gone back (a recording played
        /// again): what was delivered before does not make what comes late.
        uint64_t readClock();

        /// Earliest first; among equal times, in the order taken.
        struct Later
        {
            bool operator()(const ExecEntry& a, const ExecEntry& b) const
            {
                return a.time_ns != b.time_ns ? a.time_ns > b.time_ns : a.seq > b.seq;
            }
        };

        std::vector<ExecEntry> held_;         ///< a heap (Later): the earliest at the front
        std::vector<ExecEntry> drain_buffer_; ///< a turn's, reused

        std::atomic<int64_t> time_offset_ns_;
        Clock                clock_;

        uint64_t last_delivered_ = 0; ///< the time of the last message delivered
        uint64_t last_now_       = 0; ///< the clock as last read: to tell it went back

        std::atomic<uint64_t> late_{0};
        bool                  late_reported_  = false;
        bool                  clock_reported_ = false;
    };
} // namespace lux::communication
