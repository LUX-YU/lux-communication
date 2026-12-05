#include "lux/communication/executor/TimeOrderedCore.hpp"
#include "lux/communication/executor/TimeOrderedExecutor.hpp"
#include "lux/communication/Report.hpp"
#include "lux/communication/SubscriberBase.hpp"

#include <algorithm>
#include <limits>
#include <string>

namespace lux::communication
{
    namespace
    {
        using Steady = std::chrono::steady_clock;

        constexpr uint64_t kDayNs = 24ull * 3600 * 1'000'000'000;

        /// How long the loop sleeps at most while something is held: the
        /// clock may jump (the system clock is set, a player's clock runs
        /// faster or slower than this machine's), so it looks again.
        constexpr auto kLookAgainSystem = std::chrono::milliseconds{100};
        constexpr auto kLookAgainOwn    = std::chrono::milliseconds{10};
    }

    TimeOrderedCore::TimeOrderedCore(std::chrono::nanoseconds time_offset, Clock clock)
        : time_offset_ns_(std::max<int64_t>(time_offset.count(), 0)), clock_(std::move(clock))
    {
        drain_buffer_.reserve(64);
    }

    TimeOrderedCore::~TimeOrderedCore()
    {
        shutdown();
    }

    void TimeOrderedCore::setTimeOffset(std::chrono::nanoseconds offset)
    {
        time_offset_ns_.store(std::max<int64_t>(offset.count(), 0), std::memory_order_relaxed);
        // The loop may be asleep until a time worked out with the old offset.
        lookAgain();
    }

    std::chrono::nanoseconds TimeOrderedCore::timeOffset() const
    {
        return std::chrono::nanoseconds{time_offset_ns_.load(std::memory_order_relaxed)};
    }

    uint64_t TimeOrderedCore::now() const
    {
        if (clock_)
            return static_cast<uint64_t>(std::max<int64_t>(clock_().count(), 0));
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count());
    }

    uint64_t TimeOrderedCore::readClock()
    {
        const uint64_t now_ns = now();
        if (now_ns < last_now_)
            last_delivered_ = 0; // the clock went back (played again): ordering starts afresh
        last_now_ = now_ns;
        return now_ns;
    }

    void TimeOrderedCore::onReady(SubscriberBase* sub)
    {
        drain_buffer_.clear();
        drain(sub, drain_buffer_, takingAllReady() ? std::numeric_limits<size_t>::max() : kMaxPerTurn);
        if (drain_buffer_.empty())
            return;

        const uint64_t now_ns = readClock();
        for (auto& e : drain_buffer_)
        {
            if (e.time_ns == 0)
            {
                e.time_ns = now_ns; // no time of its own: when it was taken
            }
            else if (!clock_reported_ && (e.time_ns > now_ns ? e.time_ns - now_ns : now_ns - e.time_ns) > kDayNs)
            {
                clock_reported_ = true;
                detail::report(DiagnosticCode::ClockMismatch, {{}, sub->topicName()},
                               "message time " + std::to_string(e.time_ns) + " ns, clock " + std::to_string(now_ns) +
                                   " ns");
            }

            if (e.time_ns < last_delivered_)
            {
                // Older than one delivered already: too late to go in order.
                late_.fetch_add(1, std::memory_order_relaxed);
                if (!late_reported_)
                {
                    late_reported_ = true;
                    detail::report(DiagnosticCode::LateMessageDropped, {{}, sub->topicName()},
                                   std::to_string((last_delivered_ - e.time_ns) / 1000) + " us older");
                }
                continue;
            }
            held_.push_back(std::move(e));
            std::push_heap(held_.begin(), held_.end(), Later{});
        }
    }

    bool TimeOrderedCore::runHeld()
    {
        if (held_.empty())
            return false;

        const uint64_t now_ns = readClock();

        const uint64_t offset = static_cast<uint64_t>(time_offset_ns_.load(std::memory_order_relaxed));
        if (now_ns < offset)
            return false;
        const uint64_t cutoff = now_ns - offset; // what is at or before it goes

        bool ran = false;
        while (!held_.empty() && held_.front().time_ns <= cutoff && mayRunCallback())
        {
            std::pop_heap(held_.begin(), held_.end(), Later{});
            ExecEntry entry = std::move(held_.back());
            held_.pop_back();
            last_delivered_ = entry.time_ns;
            // No reference into held_ is kept across the callback: one that
            // stops a subscriber purges it meanwhile.
            entry.run();
            ranCallbacks(1);
            ran = true;
        }
        return ran;
    }

    std::chrono::steady_clock::time_point TimeOrderedCore::nextDue() const
    {
        if (held_.empty())
            return Steady::time_point::max();
        const auto     now_steady = Steady::now();
        const uint64_t now_ns     = now();
        const uint64_t offset     = static_cast<uint64_t>(time_offset_ns_.load(std::memory_order_relaxed));
        const uint64_t time       = held_.front().time_ns;
        const uint64_t due        = time > std::numeric_limits<uint64_t>::max() - offset
                                        ? std::numeric_limits<uint64_t>::max()
                                        : time + offset;
        if (due <= now_ns)
            return now_steady;
        const std::chrono::nanoseconds look_again = clock_ ? kLookAgainOwn : kLookAgainSystem;
        const std::chrono::nanoseconds until{static_cast<int64_t>(
            std::min<uint64_t>(due - now_ns, static_cast<uint64_t>(look_again.count())))};
        return now_steady + std::chrono::ceil<Steady::duration>(until);
    }

    void TimeOrderedCore::purge(SubscriberBase* sub)
    {
        held_.erase(std::remove_if(held_.begin(), held_.end(), [sub](const ExecEntry& e) { return e.obj == sub; }),
                    held_.end());
        std::make_heap(held_.begin(), held_.end(), Later{});
    }


    // ── The public class ──

    TimeOrderedExecutor::TimeOrderedExecutor(std::chrono::nanoseconds time_offset, Clock clock)
        : ExecutorBase(std::make_unique<TimeOrderedCore>(time_offset, std::move(clock)))
    {
    }
    TimeOrderedExecutor::~TimeOrderedExecutor() = default;

    void TimeOrderedExecutor::setTimeOffset(std::chrono::nanoseconds offset)
    {
        static_cast<TimeOrderedCore&>(core()).setTimeOffset(offset);
    }
    std::chrono::nanoseconds TimeOrderedExecutor::timeOffset() const
    {
        return static_cast<TimeOrderedCore&>(core()).timeOffset();
    }
    uint64_t TimeOrderedExecutor::lateMessageCount() const noexcept
    {
        return static_cast<TimeOrderedCore&>(core()).lateMessageCount();
    }
}
