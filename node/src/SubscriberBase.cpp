#include <lux/communication/SubscriberBase.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include <lux/communication/DiscoveryBinding.hpp>
#include <lux/communication/Inbox.hpp>
#include <lux/communication/IoThread.hpp>
#include <lux/communication/NodeImpl.hpp>
#include <lux/communication/CallbackGroupImpl.hpp>
#include <lux/communication/ExecutorCore.hpp>
#include <lux/communication/detail/TopicBase.hpp>

namespace lux::communication
{
    // ═══════════════════════════════════════════════════════════════════
    //  Remote: the way from publishers outside this process
    // ═══════════════════════════════════════════════════════════════════

    /// The subscriber's own part: it announces itself and hears of the
    /// publishers it is to get messages from — its reach and its encodings
    /// are its own — and joins their channels in its node's inbox, which
    /// reads them (see Inbox.hpp).
    struct SubscriberBase::Remote final : detail::DiscoveryBinding
    {
        /// @p codecs: what the subscriber accepts.
        Remote(SubscriberBase& self, Node& node, detail::MessageType type,
               std::vector<codec::Codec> codecs, Reach reach)
            : DiscoveryBinding(node, discovery::Role::Subscriber, self.topic_name_, type, std::move(codecs), reach),
              self_(self)
        {
        }

        /// Join the node's inbox, announce, and connect to the publishers
        /// already known.
        void connect()
        {
            inbox_ = detail::implOf(node_).inboxes().inbox(topic_name_, type_hash_);
            inbox_->attach(self_, codecs_, reach_ >= Reach::Network);
            self_.frames_ = inbox_->frames();
            // The node's socket, which datagrams from other machines reach
            // all of its subscribers by.
            const uint16_t net_port = reach_ >= Reach::Network ? detail::implOf(node_).inboxes().udpPort(about()) : 0;
            bind(net_port);
        }

        /// The reverse, for good.  On return nothing arrives from outside the
        /// process any more, and nothing here uses the node.
        void disconnect()
        {
            unbind(); // no more publishers come and go
            if (inbox_)
            {
                inbox_->leave(self_); // nothing is delivered to us any more
                inbox_.reset();
                detail::implOf(node_).inboxes().released();
            }
        }

    private:
        // DiscoveryBinding: a publisher's channel is joined, or left.
        void shmPeerFound(const discovery::TopicEndpoint& peer, codec::EncodingId encoding) override
        {
            if (const codec::Codec* c = codecOf(encoding))
                inbox_->shmFound(self_, peer, *c);
        }
        void netPeerFound(const discovery::TopicEndpoint& peer, codec::EncodingId encoding,
                          std::optional<platform::Ipv4Endpoint> at) override
        {
            if (const codec::Codec* c = codecOf(encoding))
                inbox_->netFound(self_, peer, *c, at);
        }
        void shmPeerLost(const discovery::TopicEndpoint& peer) override { inbox_->lost(self_, peer, /*shm=*/true); }
        void netPeerLost(const discovery::TopicEndpoint& peer) override { inbox_->lost(self_, peer, /*shm=*/false); }

        /// Ours, for @p encoding (one we announced: the publisher chose it from those).
        const codec::Codec* codecOf(codec::EncodingId encoding) const
        {
            for (const codec::Codec& c : codecs_)
                if (c.id == encoding)
                    return &c;
            return nullptr;
        }

        SubscriberBase&               self_;
        std::shared_ptr<detail::Inbox> inbox_;
    };

    // ── What the typed part uses of the executor and the callback group ──
    // (Here, not in the header: neither is part of what user code is built against.)

    ExecutorCore* SubscriberBase::executor() const noexcept
    {
        return callback_group_ ? CallbackGroup::Impl::executor(*callback_group_) : nullptr;
    }

    uint64_t SubscriberBase::nextSeq() const
    {
        auto* exec = executor();
        return exec ? exec->allocateSeq() : 0;
    }

    void SubscriberBase::giveBackSeq(uint64_t seq) const
    {
        if (seq == 0)
            return; // queued while no executor was attached: nobody waits for it
        if (auto* exec = executor())
            exec->skipSeq(seq);
    }

    void SubscriberBase::giveBackSeqs(std::span<const uint64_t> seqs) const
    {
        if (auto* exec = executor())
            exec->skipSeqs(seqs);
    }

    void SubscriberBase::giveBackSeq(ExecutorCore& numbered_by, uint64_t seq)
    {
        if (seq != 0)
            numbered_by.skipSeq(seq);
    }

    void SubscriberBase::notifyReady() { CallbackGroup::Impl::notify(*callback_group_, this); }

    void SubscriberBase::unpin()
    {
        if (pins_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            detail::lifetimeEvents().notifyAll(); // retire() may be waiting for the last one (and free us at once)
    }

    void SubscriberBase::noteLost(uint64_t n)
    {
        lost_messages_.fetch_add(n, std::memory_order_relaxed);
        if (opts_.on_message_lost)
            opts_.on_message_lost(n);
    }

    // ═══════════════════════════════════════════════════════════════════
    //  SubscriberBase
    // ═══════════════════════════════════════════════════════════════════

    SubscriberBase::SubscriberBase(Node* node, CallbackGroup* group, TopicSptr topic,
                                   const std::string& topic_name, detail::MessageType type,
                                   std::vector<codec::Codec> codecs, const SubscriberOptions& opts)
        : node_(node), callback_group_(group),
          topic_(std::move(topic)), topic_name_(topic_name), opts_(opts),
          has_deadline_(opts.qos.deadline.count() > 0 && static_cast<bool>(opts.qos.on_deadline_missed)),
          last_arrival_ns_(platform::steadyNowNs())
    {
        const Reach reach = std::min(node->reach(), opts.reach);
        if (reach >= Reach::Machine)
            remote_ = std::make_unique<Remote>(
                *this, *node, type, detail::offeredCodecs({node->name(), topic_name}, std::move(codecs), opts.encodings),
                reach);
    }

    SubscriberBase::~SubscriberBase()
    {
        retire(); // the derived destructor has done so already
    }

    void SubscriberBase::start()
    {
        detail::implOf(*node_).addSubscriber(this);
        detail::implOf(*callback_group_).addSubscriber(this);
        // A subscriber of a node that was stopped (Node::stop(), a shutdown)
        // is stopped from the start: it connects to nothing.  After
        // addSubscriber(): a stop() of the node that comes meanwhile sees it.
        if (detail::implOf(*node_).stopped_.load(std::memory_order_acquire))
        {
            stop();
            return;
        }
        topic_->addSubscriber(this); // last of the three: this is what publishers see

        if (remote_)
            remote_->connect();
        if (has_deadline_)
            deadline_poller_ = detail::implOf(*node_).ioThread().registerPoller([this] { return checkDeadline(); });
    }

    void SubscriberBase::stop()
    {
        if (stopped_.exchange(true))
        {
            // Somebody else is stopping it, or has.  Wait for them: the
            // caller may go on to destroy what they are still using.  They
            // may in turn be waiting for the executor we are a callback of.
            ExecutorCore::waitServing([this] { return stop_done_.load(std::memory_order_acquire); });
            return;
        }

        // The node and the callback group are alive here: each stops its
        // subscribers before it goes.

        // 1. Producers.  Each step returns only once its producer is no
        //    longer delivering to us: same-process publishers, then the
        //    node's IO thread and discovery.
        topic_->removeSubscriber(this);
        if (deadline_poller_)
        {
            detail::implOf(*node_).ioThread().unregisterPoller(deadline_poller_);
            deadline_poller_ = 0;
        }
        if (remote_)
            remote_->disconnect();

        // 2. What they left behind is dropped, and its numbers given back.
        discardQueued();

        // 3. The executor lets go of us, after the callback it may be in —
        //    which is also what makes it look at the numbers given back.
        //    Announced first: an executor letting go of our node meanwhile
        //    (removeNode(), its destructor) waits for this before it goes on
        //    (settleProducers()), so the one read here is not destroyed
        //    while release() still uses it.  Announce, then read; it takes
        //    itself off the group, then looks: one of the two sees the other.
        releasing_.fetch_add(1, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (auto* exec = executor())
            exec->release(this);
        releasing_.fetch_sub(1, std::memory_order_release);
        detail::lifetimeEvents().notifyAll(); // settleProducers() may be waiting

        stop_done_.store(true, std::memory_order_release);
        detail::lifetimeEvents().notifyAll(); // not ours: the other stop() may free us at once
    }

    void SubscriberBase::retire()
    {
        stop();
        {
            // The group and the node let go of the subscribers they still
            // have when they are destroyed first (a handle can outlive both)
            // — which may be happening on another thread at this moment.
            std::lock_guard links_lock(Node::Impl::links());
            if (callback_group_)
                detail::implOf(*callback_group_).removeSubscriber(this);
            if (node_)
                detail::implOf(*node_).removeSubscriber(this);
        }

        // Nobody finds us any more; whoever did is on their way out.  They
        // may be waiting for an executor this very thread is running.
        ExecutorCore::waitServing([this] { return pins_.load(std::memory_order_acquire) == 0; });

        // Only now: a visitor reaches the node through us (settleProducers()).
        // Having left both, nobody else writes these any more.
        callback_group_ = nullptr;
        node_ = nullptr;
    }


    void SubscriberBase::settleProducers()
    {
        // A stop() that read the executor before it was taken off the group
        // may be handing the subscriber back to it (release()): the executor
        // must outlive that.  Serving meanwhile: release() may be waiting for
        // an executor this thread runs.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        ExecutorCore::waitServing([this] { return releasing_.load(std::memory_order_acquire) == 0; });

        if (stopped())
            return; // has no producers any more

        topic_->waitForPublishers(); // same process
        detail::implOf(*node_).ioThread().settle();  // SHM and network arrive on the IO thread
    }

    std::chrono::microseconds SubscriberBase::checkDeadline()
    {
        using std::chrono::microseconds;
        const uint64_t last = last_arrival_ns_.load(std::memory_order_relaxed);
        const uint64_t now = platform::steadyNowNs();
        const auto deadline_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(opts_.qos.deadline).count());
        const uint64_t waited_ns = now > last ? now - last : 0;

        if (waited_ns <= deadline_ns)
        {
            // Not due yet: look again when it would be.
            return std::max(microseconds{(deadline_ns - waited_ns) / 1000}, microseconds{100});
        }

        // Once per gap: the next message arms it again, at a time we are not
        // told, so that is looked for once per deadline.
        if (!deadline_fired_.exchange(true))
            opts_.qos.on_deadline_missed();
        return std::max(std::chrono::duration_cast<microseconds>(opts_.qos.deadline), microseconds{100});
    }

}
