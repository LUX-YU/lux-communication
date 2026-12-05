#pragma once
/// SingleThreadedCore — what SingleThreadedExecutor (the public class) runs on.

#include <lux/communication/ExecutorCore.hpp>

namespace lux::communication
{
    /// Runs every callback on the thread that runs the executor, as the
    /// messages come.
    class LUX_COMMUNICATION_PUBLIC SingleThreadedCore : public ExecutorCore
    {
    public:
        SingleThreadedCore() = default;
        ~SingleThreadedCore() override;

    protected:
        void onReady(SubscriberBase *sub) override;
    };
} // namespace lux::communication
