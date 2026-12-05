#include "lux/communication/NodeImpl.hpp"
#include "lux/communication/CallbackGroupImpl.hpp"

#include "lux/communication/DomainImpl.hpp"

#include <mutex>

#include "lux/communication/CallbackGroup.hpp"
#include "lux/communication/ExecutorCore.hpp"
#include "lux/communication/Report.hpp"
#include "lux/communication/Inbox.hpp"
#include "lux/communication/IoThread.hpp"
#include "lux/communication/discovery/DiscoveryService.hpp"
#include "lux/communication/executor/SingleThreadedExecutor.hpp"
#include "lux/communication/transport/IoReactor.hpp"

namespace lux::communication
{
    namespace
    {
        uint32_t nextIndex()
        {
            static std::atomic<uint32_t> last{0};
            return last.fetch_add(1, std::memory_order_relaxed) + 1;
        }
    }

    Node::Node(const std::string& name, Domain& domain, const NodeOptions& opts)
        : impl_(std::make_unique<Impl>(*this, name, domain, opts))
    {
        impl_->construct();
    }

    Node::~Node()
    {
        impl_->destruct(); // while detail::implOf() still gives it: what it lets go of reaches back through the node
    }

    const std::string& Node::name() const { return impl_->node_name_; }
    uint32_t           Node::index() const { return impl_->index_; }
    Domain&            Node::domain() { return impl_->domain_; }
    const Domain&      Node::domain() const { return impl_->domain_; }
    const NodeOptions& Node::options() const { return impl_->opts_; }
    Reach              Node::reach() const { return impl_->reach_; }
    CallbackGroup&     Node::defaultCallbackGroup() { return *impl_->default_cbg_; }
    void               Node::stop() { impl_->stop(); }

    Node::Impl::Impl(Node& self, const std::string& name, Domain& domain, const NodeOptions& opts)
        : self_(self), node_name_(name), index_(nextIndex()), domain_(domain), opts_(opts)
    {
    }

    void Node::Impl::construct()
    {
        const std::string& name = node_name_;
        Domain& domain = domain_;
        default_cbg_ = std::make_unique<CallbackGroup>(self_, CallbackGroupType::MutuallyExclusive);

        // What its endpoints use to hear from other processes.  The thread
        // starts when the first of them has something for it to do, so a
        // node that stays within the process costs none.
        reactor_ = std::make_unique<transport::IoReactor>();
        io_thread_ = std::make_unique<IoThread>(*reactor_, opts_);
        inboxes_ = std::make_unique<detail::InboxTable>(self_);

        // Discovery, as far as this node reaches.  Reach::Process needs
        // none; Reach::Machine uses the SHM registry only; LAN multicast
        // (the only part that opens sockets) is for Reach::Network.
        if (opts_.reach >= Reach::Machine)
        {
            auto ds = discovery::DiscoveryService::getInstance(domain.id());
            if (!ds)
            {
                // No discovery means nobody outside this process can find us.
                // Keep working within the process instead of failing: reach_
                // stays Reach::Process and the caller can see that via reach().
                detail::report(DiagnosticCode::DiscoveryUnavailable, {name, {}}, toString(ds.error()));
            }
            else if (!(*ds)->hasMachineRegistry() && opts_.reach < Reach::Network)
            {
                // No shared memory on this platform: there is nobody to find
                // on this machine, and the node is not to look further.
                detail::report(DiagnosticCode::NoSharedMemory, {name, {}});
            }
            else
            {
                discovery_ = *ds;
                reach_ = opts_.reach;
                discovery_->start();
                // Multicast finds other machines, and on a platform without
                // shared memory the other processes of this one.  A node held
                // to the loopback interface reaches no other machine: where
                // the registry finds this machine's processes, it needs none.
                const bool loopback_only = opts_.network.local_address.isLoopback();
                if (reach_ >= Reach::Network && !(loopback_only && discovery_->hasMachineRegistry()))
                    discovery_->enableNetwork(opts_.network);

                if (!discovery_->hasMachineRegistry())
                {
                    // The same for every node of the process: said once.
                    static detail::WarnOnce said;
                    if (said.first())
                        detail::report(DiagnosticCode::NetworkInsteadOfSharedMemory, {name, {}});
                }
            }
        }

        // Last: from here on Domain::shutdown() may stop the node.
        in_domain_ = detail::implOf(domain_).join(self_);
        if (!in_domain_)
        {
            detail::report(DiagnosticCode::CreatedAfterShutdown, {name, {}});
            stop();
        }
    }

    void Node::Impl::destruct()
    {
        // First: a Domain::shutdown() stopping the node finishes, and no
        // other one comes.
        if (in_domain_)
            detail::implOf(domain_).leave(self_);
        stop();

        // What the node made goes first (in the order its members would
        // go); what holds others to the node, last.  Its subscribers have
        // left the inboxes (stop()); what is left there uses the IO thread.
        inboxes_.reset();
        io_thread_.reset();
        reactor_.reset();
        default_cbg_.reset();

        // (An executor that is being destroyed on another thread at this very
        // moment is the caller's to rule out: one of the two has to go first.)
        if (ExecutorCore* executor = executorPlace().executor)
            executor->removeNode(self_);

        std::lock_guard links_lock(links());
        {
            std::lock_guard lck(mutex_sub_);
            for (auto* sub : subscribers_.values())
            {
                sub->id_in_node_ = detail::kNoId;
                sub->node_ = nullptr;
            }
        }
        {
            std::lock_guard lck(mutex_pub_);
            for (auto* pub : publishers_.values())
            {
                pub->id_in_node_ = detail::kNoId;
                pub->node_ = nullptr;
            }
        }
        {
            std::lock_guard lck(mutex_callback_groups_);
            for (auto* group : callback_groups_.values())
            {
                detail::implOf(*group).id_in_node_ = detail::kNoId;
                detail::implOf(*group).node_ = nullptr;
            }
        }
    }

    std::mutex& Node::Impl::links()
    {
        static std::mutex mutex;
        return mutex;
    }

    // ── Who belongs to the node ──

    void Node::Impl::addCallbackGroup(CallbackGroup* group)
    {
        std::lock_guard lck(mutex_callback_groups_);
        if (callback_groups_.contains(detail::implOf(*group).id_in_node_))
            return;
        detail::implOf(*group).id_in_node_ = callback_groups_.insert(group);
        CallbackGroup::Impl::setExecutor(*group, executor_); // a group created after the node joined an executor
    }

    void Node::Impl::addPublisher(PublisherBase* pub)
    {
        std::lock_guard lck(mutex_pub_);
        if (publishers_.contains(pub->id_in_node_))
            return;
        pub->id_in_node_ = publishers_.insert(pub);
    }

    void Node::Impl::addSubscriber(SubscriberBase* sub)
    {
        std::lock_guard lck(mutex_sub_);
        if (subscribers_.contains(sub->id_in_node_))
            return;
        sub->id_in_node_ = subscribers_.insert(sub);
    }

    void Node::Impl::removeCallbackGroup(CallbackGroup* group)
    {
        std::lock_guard lck(mutex_callback_groups_);
        if (!callback_groups_.contains(detail::implOf(*group).id_in_node_))
            return;
        callback_groups_.erase(detail::implOf(*group).id_in_node_);
        detail::implOf(*group).id_in_node_ = detail::kNoId;
    }

    void Node::Impl::removePublisher(PublisherBase* pub)
    {
        std::lock_guard lck(mutex_pub_);
        if (!publishers_.contains(pub->id_in_node_))
            return;
        publishers_.erase(pub->id_in_node_);
        pub->id_in_node_ = detail::kNoId;
    }

    void Node::Impl::removeSubscriber(SubscriberBase* sub)
    {
        std::lock_guard lck(mutex_sub_);
        if (!subscribers_.contains(sub->id_in_node_))
            return;
        subscribers_.erase(sub->id_in_node_);
        sub->id_in_node_ = detail::kNoId;
    }

    // ── Visiting them ──

    std::vector<SubscriberBase*> Node::Impl::pinSubscribers()
    {
        std::lock_guard lck(mutex_sub_);
        auto subs = subscribers_.values();
        for (auto* sub : subs)
            sub->pin();
        return subs;
    }

    std::vector<PublisherBase*> Node::Impl::pinPublishers()
    {
        std::lock_guard lck(mutex_pub_);
        auto pubs = publishers_.values();
        for (auto* pub : pubs)
            pub->pin();
        return pubs;
    }

    void Node::Impl::unpin(SubscriberBase* sub) { sub->unpin(); }
    void Node::Impl::unpin(PublisherBase* pub)  { pub->unpin(); }

    std::vector<CallbackGroup*> Node::Impl::callbackGroups()
    {
        std::lock_guard lck(mutex_callback_groups_);
        return callback_groups_.values();
    }

    ExecutorCore* Node::Impl::claimExecutor(size_t id, ExecutorCore* executor)
    {
        std::lock_guard lck(mutex_callback_groups_);
        if (executor_)
            return executor_;
        id_in_executor_ = id;
        executor_ = executor;
        for (auto* group : callback_groups_.values())
            CallbackGroup::Impl::setExecutor(*group, executor);
        return nullptr;
    }

    void Node::Impl::releaseExecutor()
    {
        std::lock_guard lck(mutex_callback_groups_);
        id_in_executor_ = detail::kNoId;
        executor_ = nullptr;
        for (auto* group : callback_groups_.values())
            CallbackGroup::Impl::setExecutor(*group, nullptr);
    }

    Node::Impl::ExecutorPlace Node::Impl::executorPlace()
    {
        std::lock_guard lck(mutex_callback_groups_);
        return {executor_, id_in_executor_};
    }

    void Node::Impl::stop()
    {
        {
            // A spin(node) under way returns; one that comes later does not start.
            std::lock_guard<std::mutex> lock(spin_mutex_);
            stopped_.store(true, std::memory_order_release);
            if (spinning_)
                spinning_->stop();
        }

        // Nothing leaves the node any more, nothing arrives.
        foreachPublisher([](PublisherBase* pub) { pub->stop(); });
        foreachSubscriber([](SubscriberBase* sub) { sub->stop(); });

        io_thread_->stop();
    }

    void Node::Impl::shutDown()
    {
        stop();
        // Its executor's spin() returns too, as rclcpp's does on shutdown —
        // and the next one returns at once (ExecutorCore::addNode(), spin()).
        // Under the lock claimExecutor() and releaseExecutor() take: the executor cannot let go of
        // the node, and so cannot be destroyed, meanwhile.
        std::lock_guard lock(mutex_callback_groups_);
        if (executor_)
            executor_->stop();
    }

    // ── spin(node): an executor of the call's own, as rclcpp::spin(node) ──

    bool Node::Impl::beginSpin(ExecutorCore& exec)
    {
        std::lock_guard<std::mutex> lock(spin_mutex_);
        if (stopped_.load(std::memory_order_acquire) || spinning_)
            return false;
        if (!exec.addNode(self_))
            return false; // it has an executor
        spinning_ = &exec;
        return true;
    }

    void Node::Impl::endSpin(ExecutorCore& exec)
    {
        {
            std::lock_guard<std::mutex> lock(spin_mutex_);
            spinning_ = nullptr; // stop() leaves it alone from here on
        }
        exec.removeNode(self_);
    }

    void spin(Node& node)
    {
        SingleThreadedExecutor exec;
        if (!detail::implOf(node).beginSpin(detail::coreOf(exec)))
            return;
        exec.spin(); // until node.stop()
        detail::implOf(node).endSpin(detail::coreOf(exec));
    }

    void spinWhile(Node& node, const std::atomic<bool>& keep_going)
    {
        SingleThreadedExecutor exec;
        if (!detail::implOf(node).beginSpin(detail::coreOf(exec)))
            return;
        // Callbacks run as their messages come; keep_going is looked at
        // between them, and at least every 10 ms.
        while (keep_going.load(std::memory_order_acquire) && !detail::implOf(node).stopped_.load(std::memory_order_acquire))
        {
            exec.spinOnce(std::chrono::milliseconds{10});
            exec.spinSome();
        }
        detail::implOf(node).endSpin(detail::coreOf(exec));
    }
}
