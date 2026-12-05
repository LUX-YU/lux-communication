#pragma once
/// CallbackGroup::Impl — who is in a callback group, and the node it belongs
/// to.  The group's executor stays in CallbackGroup itself (read for every
/// message queued); the functions about it are static here and take the group.

#include <atomic>
#include <cstddef>
#include <mutex>
#include <vector>

#include <lux/communication/CallbackGroup.hpp>
#include <lux/communication/detail/NoId.hpp>
#include <lux/cxx/container/SparseSet.hpp>

namespace lux::communication
{
    class SubscriberBase;

    struct CallbackGroup::Impl
    {
        explicit Impl(Node& node) : node_(&node) {}

        void addSubscriber(SubscriberBase* sub);
        void removeSubscriber(SubscriberBase* sub);

        /// Call @p func for each subscriber in the group; the one being
        /// visited does not go away until its call returns.
        template <typename Func>
        void foreachSubscriber(Func&& func)
        {
            for (auto* sub : pinSubscribers())
            {
                func(sub);
                unpin(sub);
            }
        }

        std::vector<SubscriberBase*> pinSubscribers();
        static void unpin(SubscriberBase* sub);

        /// A message was queued for @p sub: have the executor take it.
        /// With no executor attached this does nothing; ExecutorCore::addNode()
        /// looks at every subscriber's queue when one is.
        static void notify(CallbackGroup& group, SubscriberBase* sub);

        /// The executor serving @p group, if any.  It changes only through
        /// ExecutorCore (addNode / removeNode / its destructor), which waits
        /// for whoever read the old value on their way to a subscriber.
        static ExecutorCore* executor(const CallbackGroup& group)
        {
            return group.executor_.load(std::memory_order_acquire);
        }
        static void setExecutor(CallbackGroup& group, ExecutorCore* executor)
        {
            group.executor_.store(executor, std::memory_order_seq_cst);
        }

        Node*  node_; ///< null once the node is gone
        size_t id_in_node_{detail::kNoId};

        mutable std::mutex                       mutex_;
        lux::cxx::AutoSparseSet<SubscriberBase*> subscribers_;
    };
}
