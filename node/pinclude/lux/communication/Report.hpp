#pragma once
/// The library's side of Diagnostics.hpp: making a report, and reporting a
/// condition once until it clears.
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

#include <lux/communication/Diagnostics.hpp>
#include <lux/communication/platform/PlatformDefs.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::detail
{
    /// Whom a report is about: a node and a topic, either of which may be empty.
    struct About
    {
        std::string_view node;
        std::string_view topic;
    };

    /// Make a report: to the handler installed, or to stderr.
    LUX_COMMUNICATION_PUBLIC void report(DiagnosticCode code, About about, std::string_view detail = {}) noexcept;

    /// A condition reported when it starts, not each time it is seen while
    /// it lasts — and again when it comes back after it had cleared:
    ///
    ///     uint64_t again = 0;
    ///     if (stall_.first(again)) report(DiagnosticCode::SubscriberStalled, ..., WarnOnce::since(again));
    ///     ...
    ///     stall_.rearm(); // it has room again
    ///
    /// A condition that clears and comes back over and over (a pool that is
    /// full, has room, is full again) is not reported each time: a comeback
    /// within kInterval of the last report is counted instead, and reported —
    /// if it has not cleared again by then — once the interval has passed,
    /// with how many times it came back meanwhile (@p again).
    ///
    /// first() and rearm() may be called from any thread.  A copy carries the
    /// state along (for the structs and containers it lives in).
    class WarnOnce
    {
    public:
        static constexpr uint64_t kInterval = 1'000'000'000; ///< ns: a condition that comes back is reported at most once a second

        WarnOnce() = default;
        /// (A shorter interval, for tests.)
        explicit WarnOnce(uint64_t interval_ns) noexcept : interval_ns_(interval_ns) {}
        WarnOnce(const WarnOnce& other) noexcept : interval_ns_(other.interval_ns_) { *this = other; }
        WarnOnce& operator=(const WarnOnce& other) noexcept
        {
            said_.store(other.said_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            pending_.store(other.pending_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            last_ns_.store(other.last_ns_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            again_.store(other.again_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            interval_ns_ = other.interval_ns_;
            return *this;
        }

        /// True for the one caller that is to report: the condition started
        /// (not reported since construction or the last rearm()), or a
        /// comeback that was held back is due.  @p again: how many times it
        /// came back since the last report without being reported.
        bool first(uint64_t& again) noexcept
        {
            if (said_.load(std::memory_order_relaxed))
            {
                // Seen while it lasts: only a held-back comeback may be due.
                if (!pending_.load(std::memory_order_relaxed) ||
                    platform::steadyNowNs() - last_ns_.load(std::memory_order_relaxed) < interval_ns_ ||
                    !pending_.exchange(false, std::memory_order_relaxed))
                    return false;
                return claim(again);
            }
            if (said_.exchange(true, std::memory_order_relaxed))
                return false;
            const uint64_t last = last_ns_.load(std::memory_order_relaxed);
            if (last != 0 && platform::steadyNowNs() - last < interval_ns_)
            {
                again_.fetch_add(1, std::memory_order_relaxed);
                pending_.store(true, std::memory_order_relaxed);
                return false;
            }
            return claim(again);
        }

        /// For a condition reported once and never cleared.
        bool first() noexcept
        {
            uint64_t again = 0;
            return first(again);
        }

        /// What was reported has cleared: the next time is reported again
        /// (or counted, see above).  Costs a load while there is nothing to clear.
        void rearm() noexcept
        {
            if (said_.load(std::memory_order_relaxed))
            {
                pending_.store(false, std::memory_order_relaxed);
                said_.store(false, std::memory_order_relaxed);
            }
        }

        /// The words a report adds for @p again (empty for 0).
        static std::string since(uint64_t again)
        {
            if (again == 0)
                return {};
            return "; it came back " + std::to_string(again) + (again == 1 ? " time" : " times") +
                   " since it was last reported";
        }

    private:
        bool claim(uint64_t& again) noexcept
        {
            last_ns_.store(platform::steadyNowNs(), std::memory_order_relaxed);
            again = again_.exchange(0, std::memory_order_relaxed);
            return true;
        }

        std::atomic<bool>     said_{false};    ///< reported (or held back) and not cleared since
        std::atomic<bool>     pending_{false}; ///< a comeback held back, not reported yet
        std::atomic<uint64_t> last_ns_{0};     ///< when it was last reported (0 = never)
        std::atomic<uint64_t> again_{0};       ///< comebacks held back since then
        uint64_t              interval_ns_ = kInterval;
    };
} // namespace lux::communication::detail
