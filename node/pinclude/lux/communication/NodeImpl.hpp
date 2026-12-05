#pragma once
/// Node::Impl — what a node holds: who belongs to it (publishers, subscribers,
/// callback groups), the executor it is in, and what its endpoints reach other
/// processes with (the IO thread and its reactor, the inboxes, discovery).
///
/// Node itself (the public header) is the user's handle: it has this and
/// nothing else, so that nothing here is part of what user code is built
/// against.  The library reaches it through detail::implOf().

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <lux/communication/Node.hpp>
#include <lux/communication/detail/Access.hpp>
#include <lux/communication/detail/NoId.hpp>
#include <lux/cxx/container/SparseSet.hpp>

namespace lux::communication
{
    class ExecutorCore;
    class PublisherBase;
    class SubscriberBase;
    class IoThread;
    namespace discovery { class DiscoveryService; }
    namespace transport { class IoReactor; }
    namespace detail { class InboxTable; }

    struct Node::Impl
    {
        Impl(Node& self, const std::string& name, Domain& domain, const NodeOptions& opts);

        /// What Node's constructor does once this exists, and its destructor
        /// before this goes (the node is still whole for both).
        void construct();
        void destruct();

        /// Node::stop().
        void stop();

        // ── Who belongs to the node ──

        /// Held wherever a node, a callback group and an endpoint let go of
        /// one another in their destructors, which may run on different
        /// threads at the same moment: the one that comes second finds the
        /// pointer cleared instead of dangling.  Process-wide; only ever
        /// taken when one of them is destroyed.
        static std::mutex& links();

        void addCallbackGroup(CallbackGroup* group);
        void addPublisher(PublisherBase* pub);
        void addSubscriber(SubscriberBase* sub);

        void removeCallbackGroup(CallbackGroup* group);
        void removePublisher(PublisherBase* pub);
        void removeSubscriber(SubscriberBase* sub);

        /// The node's endpoints, each pinned: its destructor waits until the
        /// matching unpin().
        std::vector<SubscriberBase*> pinSubscribers();
        std::vector<PublisherBase*>  pinPublishers();
        static void unpin(SubscriberBase* sub);
        static void unpin(PublisherBase* pub);

        std::vector<CallbackGroup*> callbackGroups();

        /// Call @p func for each subscriber of the node.  An endpoint lives
        /// as long as its handle, which may be dropped on another thread at
        /// any moment; the one being visited is kept from going away until
        /// its call returns (see SubscriberBase::retire()).
        template <typename Func>
        void foreachSubscriber(Func&& func)
        {
            for (auto* sub : pinSubscribers())
            {
                func(sub);
                unpin(sub);
            }
        }

        /// The same for the node's publishers.
        template <typename Func>
        void foreachPublisher(Func&& func)
        {
            for (auto* pub : pinPublishers())
            {
                func(pub);
                unpin(pub);
            }
        }

        /// @p executor takes the node, as its node number @p id — unless
        /// the node has an executor already: then that one is returned (it
        /// may be @p executor itself) and nothing changes.  nullptr: taken.
        /// Two executors that add one node at the same time are settled here.
        ExecutorCore* claimExecutor(size_t id, ExecutorCore* executor);
        /// The node leaves the executor it had.
        void releaseExecutor();
        /// Its executor (nullptr: none), and its node number there.
        struct ExecutorPlace
        {
            ExecutorCore* executor;
            size_t        id;
        };
        ExecutorPlace executorPlace();

        /// spin(node): @p exec, the call's own, takes the node, unless it is
        /// stopped or has an executor already.  stop() then stops @p exec.
        bool beginSpin(ExecutorCore& exec);
        void endSpin(ExecutorCore& exec);

        std::mutex         spin_mutex_;
        ExecutorCore*      spinning_ = nullptr; ///< the executor of a spin(node) under way; spin_mutex_
        std::atomic<bool>  stopped_{false};

        /// Domain::shutdown(): stop(), and stop the executor the node is in.
        void shutDown();
        bool in_domain_ = false; ///< counted by the domain (Domain::join())

        // For the node's endpoints: how they reach other processes.
        IoThread&                    ioThread() { return *io_thread_; }
        transport::IoReactor&        reactor() { return *reactor_; }
        /// The discovery service of this node's domain; null exactly when
        /// reach() is Reach::Process.
        discovery::DiscoveryService* discovery() const { return discovery_; }
        /// Where messages from other processes arrive (see Inbox.hpp).
        detail::InboxTable&          inboxes() { return *inboxes_; }

        // First: the last to go (see destruct()).
        Node&       self_; ///< the node this is of
        std::string node_name_;
        const uint32_t index_;
        Domain&     domain_;

        std::mutex                               mutex_callback_groups_;
        std::mutex                               mutex_pub_;
        std::mutex                               mutex_sub_;
        lux::cxx::AutoSparseSet<PublisherBase*>  publishers_;
        lux::cxx::AutoSparseSet<SubscriberBase*> subscribers_;
        lux::cxx::AutoSparseSet<CallbackGroup*>  callback_groups_;

        // Which executor has the node: mutex_callback_groups_ (claimExecutor()).
        size_t        id_in_executor_{detail::kNoId};
        ExecutorCore* executor_{nullptr};

        NodeOptions                           opts_;
        Reach                                 reach_     = Reach::Process;
        discovery::DiscoveryService*          discovery_ = nullptr;
        std::unique_ptr<CallbackGroup>    default_cbg_;
        std::unique_ptr<transport::IoReactor> reactor_;
        std::unique_ptr<IoThread>             io_thread_;
        std::unique_ptr<detail::InboxTable>   inboxes_;
    };
}
