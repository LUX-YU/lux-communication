#pragma once

#include <cstddef>

#include <lux/communication/ExecutorBase.hpp>

namespace lux::communication
{
    /// Runs callbacks on a pool of worker threads, as rclcpp's
    /// MultiThreadedExecutor does:
    ///
    /// - A MutuallyExclusive group (a node's default group is one) runs one
    ///   callback at a time, on whichever worker is free; different groups
    ///   run at the same time.
    /// - A Reentrant group's callbacks run at the same time, the same
    ///   subscriber's included — in no particular order.
    ///
    /// spin() returns once the callbacks it handed to the pool have finished
    /// as well.  spinOnce(), spinSome() and spinAll() run callbacks on the
    /// calling thread, as rclcpp's do.
    class LUX_COMMUNICATION_PUBLIC MultiThreadedExecutor final : public ExecutorBase
    {
    public:
        /// @p number_of_threads: how many callbacks may run at once; 0 = as
        /// many as the machine has cores, at least 2 (rclcpp's default).
        explicit MultiThreadedExecutor(size_t number_of_threads = 0);
        ~MultiThreadedExecutor() override;
    };
} // namespace lux::communication
