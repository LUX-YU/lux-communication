#include "lux/communication/ExecutorBase.hpp"

#include <utility>

#include "lux/communication/ExecutorCore.hpp"

namespace lux::communication
{
    ExecutorBase::ExecutorBase(std::unique_ptr<ExecutorCore> core) : core_(std::move(core)) {}

    // The core's destructor does the work: it stops, waits for the threads
    // still running it, and lets go of the nodes.
    ExecutorBase::~ExecutorBase() = default;

    bool ExecutorBase::addNode(Node& node) { return core_->addNode(node); }
    void ExecutorBase::removeNode(Node& node) { core_->removeNode(node); }
    void ExecutorBase::spin() { core_->spin(); }
    void ExecutorBase::spinOnce(std::chrono::nanoseconds timeout) { core_->spinOnce(timeout); }
    void ExecutorBase::spinSome(std::chrono::nanoseconds max_duration) { core_->spinSome(max_duration); }
    void ExecutorBase::spinAll(std::chrono::nanoseconds max_duration) { core_->spinAll(max_duration); }
    void ExecutorBase::start() { core_->start(); }
    void ExecutorBase::stop() { core_->stop(); }
    void ExecutorBase::join() { core_->join(); }
}
