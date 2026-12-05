#include "lux/communication/DomainImpl.hpp"

#include <algorithm>

#include "lux/communication/NodeImpl.hpp"
#include "lux/communication/detail/TopicBase.hpp"

namespace lux::communication
{
    namespace
    {
        /// The domains of the process, for shutdown().
        struct Domains
        {
            std::atomic<bool>       shut_down{false};
            std::mutex              mutex;
            std::condition_variable cv;
            std::vector<Domain*>    all;          ///< mutex
            size_t                  stopping = 0; ///< shutdown() calls under way; mutex
        };

        /// Made by the first domain, so it outlives every domain with static
        /// storage, defaultDomain() among them.
        Domains& domains()
        {
            static Domains instance;
            return instance;
        }
    }

    Domain::Domain(size_t id)
        : impl_(std::make_unique<Impl>(id))
    {
        auto& d = domains();
        std::lock_guard lock(d.mutex);
        d.all.push_back(this);
    }

    Domain::~Domain()
    {
        auto& d = domains();
        std::unique_lock lock(d.mutex);
        d.cv.wait(lock, [&] { return d.stopping == 0; }); // shutdown() may be stopping this one
        std::erase(d.all, this);
    }

    Domain& Domain::defaultDomain()
    {
        static Domain instance{0};
        return instance;
    }

    size_t Domain::id() const { return impl_->id_; }
    bool   Domain::ok() const { return impl_->ok(); }

    bool Domain::Impl::ok() const
    {
        return !shut_down_.load(std::memory_order_acquire) && !domains().shut_down.load(std::memory_order_acquire);
    }

    bool Domain::Impl::join(Node& node)
    {
        std::lock_guard lock(nodes_mutex_);
        if (!ok())
            return false;
        nodes_.push_back(&node);
        return true;
    }

    void Domain::Impl::leave(Node& node)
    {
        std::unique_lock lock(nodes_mutex_);
        nodes_cv_.wait(lock, [&] { return stopping_ == 0; }); // shutdown() may be stopping this one
        std::erase(nodes_, &node);
    }

    void Domain::shutdown()
    {
        Impl& m = *impl_;

        // Raised under the lock join() looks at it under: a node that comes
        // meanwhile is either in the list taken here or sees it raised.
        std::vector<Node*> nodes;
        {
            std::lock_guard lock(m.nodes_mutex_);
            m.shut_down_.store(true, std::memory_order_release);
            nodes = m.nodes_;
            ++m.stopping_;
        }
        // Without the lock: a callback of one of the nodes may create a node.
        // The nodes in the list cannot go meanwhile (leave() waits).
        for (Node* node : nodes)
            detail::implOf(*node).shutDown();
        {
            std::lock_guard lock(m.nodes_mutex_);
            --m.stopping_;
        }
        m.nodes_cv_.notify_all();
    }

    void shutdown()
    {
        auto& d = domains();
        std::vector<Domain*> all;
        {
            // The same: a domain that comes meanwhile is in the list, or
            // its ok() sees the flag.
            std::lock_guard lock(d.mutex);
            d.shut_down.store(true, std::memory_order_release);
            all = d.all;
            ++d.stopping;
        }
        for (Domain* domain : all)
            domain->shutdown();
        {
            std::lock_guard lock(d.mutex);
            --d.stopping;
        }
        d.cv.notify_all();
    }

    bool ok()
    {
        return !domains().shut_down.load(std::memory_order_acquire);
    }

    TopicSptr Domain::createOrGetTopic(const std::string& name, const lux::cxx::basic_type_info& type)
    {
        Impl& m = *impl_;
        std::lock_guard<std::mutex> lock(m.mutex_);

        // Entries of topics that have gone are dropped as we come across
        // them: the one asked for here, and — so that names used once do not
        // pile up — all of them whenever the table has doubled.
        if (m.topics_.size() >= m.sweep_at_)
        {
            std::erase_if(m.topics_, [](const auto& entry) { return entry.second.expired(); });
            m.sweep_at_ = m.topics_.size() * 2 + 16;
        }

        auto& slot = m.topics_[Impl::TopicKey{name, type}];
        if (auto alive = slot.lock())
            return alive;

        auto topic = std::make_shared<TopicBase>();
        slot = topic;
        return topic;
    }
}
