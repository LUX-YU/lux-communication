#include <lux/communication/detail/TopicBase.hpp>
#include <lux/communication/SubscriberBase.hpp>

#include <algorithm>
#include <thread>

namespace lux::communication
{
    TopicBase::TopicBase()
    {
        lists_.push_back(std::make_unique<const SubscriberList>());
        current_.store(lists_.back().get(), std::memory_order_seq_cst);
    }

    TopicBase::~TopicBase() = default;

    // ── Publishers ──

    void TopicBase::addWalker(WalkCount* walking)
    {
        std::lock_guard<std::mutex> lck(mutex_);
        walkers_.push_back(walking);
    }

    size_t TopicBase::subscriberCount()
    {
        std::lock_guard<std::mutex> lck(mutex_);
        return subscribers_.size();
    }

    void TopicBase::removeWalker(WalkCount* walking)
    {
        std::lock_guard<std::mutex> lck(mutex_);
        std::erase(walkers_, walking);
    }

    // ── Subscribers ──

    void TopicBase::addSubscriber(SubscriberBase* sub)
    {
        std::lock_guard<std::mutex> lck(mutex_);
        if (subscribers_.contains(sub->id_in_topic_))
            return;
        sub->id_in_topic_ = subscribers_.insert(sub);

        // Nobody has to wait for a subscriber that arrives: a walk under way
        // simply does not see it yet, and keeps the list it has.
        replaceList(/*nobody_walking=*/false);
    }

    void TopicBase::removeSubscriber(SubscriberBase* sub)
    {
        std::lock_guard<std::mutex> lck(mutex_);
        if (!subscribers_.contains(sub->id_in_topic_))
            return;

        closeGateAndDrain();
        subscribers_.erase(sub->id_in_topic_);
        sub->id_in_topic_ = detail::kNoId;
        replaceList(/*nobody_walking=*/true);
        gate_.open();
    }

    void TopicBase::waitForPublishers()
    {
        std::lock_guard<std::mutex> lck(mutex_);
        closeGateAndDrain();
        gate_.open();
    }

    // ── The list ──

    void TopicBase::closeGateAndDrain()
    {
        // New walks stay out from here on (see Walk), so each count can only
        // fall to zero and stay there.
        gate_.shut();
        for (auto* walking : walkers_)
            gate_.waitEmpty(*walking);
    }

    bool TopicBase::noWalkUnderWay() const
    {
        // A publisher seen idle here, after the list was replaced, picks up
        // the new list on its next walk; it holds none now.
        return std::all_of(walkers_.begin(), walkers_.end(), [](const WalkCount* walking)
                           { return walking->load(std::memory_order_seq_cst) == 0; });
    }

    void TopicBase::replaceList(bool nobody_walking)
    {
        lists_.push_back(std::make_unique<const SubscriberList>(subscribers_.values()));
        current_.store(lists_.back().get(), std::memory_order_seq_cst);

        // The lists replaced so far go once no walk can still hold one.
        if (nobody_walking || noWalkUnderWay())
            lists_.erase(lists_.begin(), lists_.end() - 1);
    }
}
