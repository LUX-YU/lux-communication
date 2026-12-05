#pragma once

#include <chrono>
#include <cstddef>

namespace lux::communication::detail
{
    /// How one executor turn takes messages from a subscriber
    /// (SubscriberBase::take()).
    struct TakeLimits
    {
        /// The most callbacks to run; fewer when fewer were queued as the
        /// turn began (what comes meanwhile waits for the next turn).
        size_t most = 0;
        /// Not starting another callback once this is past.
        std::chrono::steady_clock::time_point until = std::chrono::steady_clock::time_point::max();
        /// Other threads may take from the queue meanwhile (a Reentrant group
        /// on a MultiThreadedExecutor): the subscriber is put back on the
        /// ready queue as soon as its first message is taken, not after the
        /// turn.
        bool shared = false;
    };
} // namespace lux::communication::detail
