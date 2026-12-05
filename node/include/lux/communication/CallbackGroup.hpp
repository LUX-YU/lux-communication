#pragma once
#include <atomic>
#include <memory>

#include <lux/communication/visibility.h>

namespace lux::communication
{
    class Node;
    class ExecutorCore;
    namespace detail { struct Access; }

    enum class CallbackGroupType
    {
        MutuallyExclusive, ///< callbacks of the group never run at the same time
        Reentrant          ///< callbacks of the group may run concurrently
    };

    /// A set of subscribers whose callbacks an executor schedules together.
    /// Every node has a default group; create more (and pass them to
    /// createSubscriber()) to say which callbacks may overlap.
    class LUX_COMMUNICATION_PUBLIC CallbackGroup
    {
    public:
        explicit CallbackGroup(Node& node,
                               CallbackGroupType type = CallbackGroupType::MutuallyExclusive);

        /// Stops the subscribers that are still in the group: they cannot
        /// work without one.  The group may go before or after its node, but
        /// not at the same moment on another thread.
        ~CallbackGroup();

        CallbackGroup(const CallbackGroup&)            = delete;
        CallbackGroup& operator=(const CallbackGroup&) = delete;

        CallbackGroupType type() const { return type_; }

        /// The group's internals: an incomplete type outside the library,
        /// which reaches them through detail::Access.
        struct Impl;

    private:
        friend struct detail::Access;

        const CallbackGroupType type_;
        /// The executor serving the group, if any.  Read for every message
        /// queued, so it is here rather than behind impl_.
        std::atomic<ExecutorCore*> executor_{nullptr};
        std::unique_ptr<Impl>      impl_;
    };
}
