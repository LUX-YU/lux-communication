#pragma once
/// The library's side of Diagnostics.hpp: making a report, and reporting a
/// condition once until it clears.
#include <atomic>
#include <string_view>

#include <lux/communication/Diagnostics.hpp>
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
    ///     if (stall_.first()) report(DiagnosticCode::SubscriberStalled, ...);
    ///     ...
    ///     stall_.rearm(); // it has room again
    ///
    /// first() and rearm() may be called from any thread.  A copy carries the
    /// state along (for the structs and containers it lives in).
    class WarnOnce
    {
    public:
        WarnOnce() = default;
        WarnOnce(const WarnOnce& other) noexcept : said_(other.said_.load(std::memory_order_relaxed)) {}
        WarnOnce& operator=(const WarnOnce& other) noexcept
        {
            said_.store(other.said_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            return *this;
        }

        /// True for the one caller that is to report, when not reported since
        /// construction or the last rearm().
        bool first() noexcept
        {
            return !said_.load(std::memory_order_relaxed) && !said_.exchange(true, std::memory_order_relaxed);
        }

        /// What was reported has cleared: the next time is reported again.
        /// Costs a load while there is nothing to clear.
        void rearm() noexcept
        {
            if (said_.load(std::memory_order_relaxed))
                said_.store(false, std::memory_order_relaxed);
        }

    private:
        std::atomic<bool> said_{false};
    };
} // namespace lux::communication::detail
