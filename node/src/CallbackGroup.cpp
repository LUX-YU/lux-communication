#include "lux/communication/CallbackGroupImpl.hpp"
#include "lux/communication/ExecutorCore.hpp"
#include "lux/communication/NodeImpl.hpp"
#include "lux/communication/SubscriberBase.hpp"

namespace lux::communication
{
    CallbackGroup::CallbackGroup(Node& node, CallbackGroupType type)
        : type_(type), impl_(std::make_unique<Impl>(node))
    {
        detail::implOf(node).addCallbackGroup(this);
    }

    CallbackGroup::~CallbackGroup()
    {
        // May wait for an executor, so before any lock is taken.
        impl_->foreachSubscriber([](SubscriberBase* sub) { sub->stop(); });

        // Their handles may outlive the group, as the group may its node.
        std::lock_guard links_lock(Node::Impl::links());
        {
            std::lock_guard<std::mutex> lock(impl_->mutex_);
            for (auto* sub : impl_->subscribers_.values())
            {
                sub->id_in_callback_group_ = detail::kNoId;
                sub->callback_group_ = nullptr;
            }
        }
        if (impl_->node_)
            detail::implOf(*impl_->node_).removeCallbackGroup(this);
    }

    std::vector<SubscriberBase*> CallbackGroup::Impl::pinSubscribers()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto subs = subscribers_.values();
        for (auto* sub : subs)
            sub->pin();
        return subs;
    }

    void CallbackGroup::Impl::unpin(SubscriberBase* sub) { sub->unpin(); }

    void CallbackGroup::Impl::notify(CallbackGroup& group, SubscriberBase* sub)
    {
        // Order the caller's queue push before the flag test (pairs with the
        // fence in SubscriberBase::clearReady; see the comment there).
        std::atomic_thread_fence(std::memory_order_seq_cst);
        // Already set, as it is while the executor has yet to come round:
        // nothing to claim.  A plain look, after the fence, is enough — if it
        // sees the flag before clearReady() cleared it, the executor's look
        // at the queue after its own fence sees our push.  It saves the
        // read-modify-write of every message but the first of a run.
        if (sub->ready_flag_.test(std::memory_order_relaxed))
            return;
        for (;;)
        {
            // fast-path: if flag was clear, set it and enqueue once
            if (sub->ready_flag_.test_and_set(std::memory_order_acq_rel))
                return;
            if (auto ex = group.executor_.load(std::memory_order_seq_cst)) {
                ex->enqueueReady(sub);
                return;
            }
            // No executor to tell.  Give the claim back, or the one attached
            // later could never schedule this subscriber — and look again:
            // it may have been attached, and have found the flag taken, in
            // between (same store-buffer pattern as above, flag vs executor_).
            sub->ready_flag_.clear(std::memory_order_seq_cst);
            if (!group.executor_.load(std::memory_order_seq_cst))
                return;
        }
    }

    void CallbackGroup::Impl::addSubscriber(SubscriberBase* sub)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (subscribers_.contains(sub->id_in_callback_group_))
            return;
        sub->id_in_callback_group_ = subscribers_.insert(sub);
    }

    void CallbackGroup::Impl::removeSubscriber(SubscriberBase* sub)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (subscribers_.erase(sub->id_in_callback_group_))
            sub->id_in_callback_group_ = detail::kNoId;
    }
}
