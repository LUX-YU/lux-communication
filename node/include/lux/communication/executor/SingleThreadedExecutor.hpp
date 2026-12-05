#pragma once

#include <lux/communication/ExecutorBase.hpp>

namespace lux::communication
{
    /// Runs every callback on the thread that runs the executor, as the
    /// messages come.
    class LUX_COMMUNICATION_PUBLIC SingleThreadedExecutor final : public ExecutorBase
    {
    public:
        SingleThreadedExecutor();
        ~SingleThreadedExecutor() override;
    };
} // namespace lux::communication
