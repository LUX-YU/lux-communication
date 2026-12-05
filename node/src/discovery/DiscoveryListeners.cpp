/// DiscoveryService: delivering events to listeners; adding and removing them.
#include "lux/communication/discovery/DiscoveryServiceImpl.hpp"

namespace lux::communication::discovery
{
    void DiscoveryService::Impl::fire(DiscoveryEventType type, const TopicEndpoint &ep)
    {
        std::lock_guard<std::mutex> one_at_a_time(fire_mutex);
        firing_thread.store(std::this_thread::get_id(), std::memory_order_seq_cst);
        std::vector<std::shared_ptr<Listener>> targets;
        {
            std::lock_guard<std::mutex> lck(listener_mutex);
            for (const auto &l : listeners)
                if (l->topic.empty() || l->topic == ep.topic_name)
                    targets.push_back(l);
        }
        const DiscoveryEvent event{type, ep};
        for (const auto &l : targets)
        {
            {
                // Removed since (by an earlier callback of this event):
                // not called any more.  Otherwise removeListener() from
                // now on waits for this call.
                std::lock_guard<std::mutex> lck(listener_mutex);
                if (l->removed)
                    continue;
                calling.store(l->id, std::memory_order_seq_cst);
            }
            l->callback(event);
            calling.store(0, std::memory_order_seq_cst);
            detail::lifetimeEvents().notifyAll();
        }
        firing_thread.store(std::thread::id{}, std::memory_order_seq_cst);
    }

    // ════════════════════════════════════════════════════════════════════════════
    //  Event listeners
    // ════════════════════════════════════════════════════════════════════════════

    uint64_t DiscoveryService::addListener(
        const std::string &topic_name, DiscoveryCallback callback)
    {
        std::lock_guard<std::mutex> lck(impl_->listener_mutex);
        uint64_t id = impl_->next_listener_id++;
        impl_->listeners.push_back(std::make_shared<Impl::Listener>(Impl::Listener{id, topic_name, std::move(callback)}));
        return id;
    }

    void DiscoveryService::removeListener(uint64_t listener_id)
    {
        {
            std::lock_guard<std::mutex> lck(impl_->listener_mutex);
            std::erase_if(impl_->listeners, [listener_id](const auto &l)
                          {
                              if (l->id != listener_id)
                                  return false;
                              l->removed = true;
                              return true;
                          });
        }
        // From a callback (this thread delivers the event): the one running
        // is that callback, which is not waited for — it would be waiting
        // for itself.
        if (impl_->firing_thread.load(std::memory_order_seq_cst) == std::this_thread::get_id())
            return;
        detail::lifetimeEvents().waitUntil(
            [&] { return impl_->calling.load(std::memory_order_seq_cst) != listener_id; });
    }
} // namespace lux::communication::discovery
