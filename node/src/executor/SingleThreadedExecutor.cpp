#include "lux/communication/executor/SingleThreadedCore.hpp"
#include "lux/communication/executor/SingleThreadedExecutor.hpp"
#include "lux/communication/SubscriberBase.hpp"

namespace lux::communication
{
    SingleThreadedCore::~SingleThreadedCore()
    {
        shutdown();
    }

    void SingleThreadedCore::onReady(SubscriberBase* sub)
    {
        take(sub);
    }


    // ── The public class ──

    SingleThreadedExecutor::SingleThreadedExecutor() : ExecutorBase(std::make_unique<SingleThreadedCore>()) {}
    SingleThreadedExecutor::~SingleThreadedExecutor() = default;
}
