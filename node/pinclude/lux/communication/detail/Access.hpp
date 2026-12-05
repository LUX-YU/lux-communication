#pragma once
/// How the library reaches the internals behind the public handles: Node,
/// Domain, CallbackGroup and the executors declare this one friend and expose nothing else.

#include <lux/communication/CallbackGroup.hpp>
#include <lux/communication/Domain.hpp>
#include <lux/communication/ExecutorBase.hpp>
#include <lux/communication/Node.hpp>

namespace lux::communication::detail
{
    struct Access
    {
        static Node::Impl&   impl(const Node& node) noexcept { return *node.impl_; }
        static Domain::Impl& impl(const Domain& domain) noexcept { return *domain.impl_; }
        static CallbackGroup::Impl& impl(const CallbackGroup& group) noexcept { return *group.impl_; }
        static ExecutorCore& core(const ExecutorBase& exec) noexcept { return *exec.core_; }
    };

    inline Node::Impl&   implOf(const Node& node) noexcept { return Access::impl(node); }
    inline Domain::Impl& implOf(const Domain& domain) noexcept { return Access::impl(domain); }
    inline CallbackGroup::Impl& implOf(const CallbackGroup& group) noexcept { return Access::impl(group); }
    inline ExecutorCore& coreOf(const ExecutorBase& exec) noexcept { return Access::core(exec); }
}
