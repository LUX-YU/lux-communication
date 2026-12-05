#include <lux/communication/PublisherBase.hpp>

#include <lux/communication/PublisherRemote.hpp>

namespace lux::communication
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
    }

    // ── PoolLoan ──

    void detail::PoolLoan::release() noexcept
    {
        // Ours is one reference on the block; readers hold their own.
        if (pool)
            static_cast<transport::ShmDataPool*>(pool.get())->release(pool_offset);
        pool.reset();
        payload = nullptr;
    }

    PublisherBase::Remote::Remote(PublisherBase& self, Node& node, detail::MessageType type,
                                  std::vector<codec::Codec> codecs, const PublisherOptions& opts,
                                  Reach reach)
        : DiscoveryBinding(node, discovery::Role::Publisher, self.topic_name_, type, std::move(codecs), reach),
          self_(self), opts_(opts), reliable_(opts.qos.reliability == Reliability::Reliable)
    {
        for (size_t i = 0; i < codecs_.size(); ++i)
            if (codecs_[i].in_place && in_place_codec_ < 0)
                in_place_codec_ = static_cast<int>(i);

        const uint32_t slot_room = opts_.shm.ring_slot_size > sizeof(transport::SlotHeader)
                                       ? transport::maxSlotPayload(opts_.shm.ring_slot_size)
                                       : 0;
        max_inline_size_ = slot_room > sizeof(transport::FrameHeader)
                               ? slot_room - static_cast<uint32_t>(sizeof(transport::FrameHeader))
                               : 0;

        if (opts_.qos.bandwidth_limit > 0)
            bandwidth_limiter_ = std::make_unique<TokenBucket>(opts_.qos.bandwidth_limit);
    }

    void PublisherBase::Remote::connect()
    {
        bind(reach_ >= Reach::Network ? listen() : 0);
        // What subscribers will know what we send by: worked out the same
        // way from what we just announced.
        publisher_tag_ = self_id_.tag();
    }

    void PublisherBase::Remote::disconnect()
    {
        // 0. No send() sends from here on, other than one already doing so
        //    (stop() has just raised its flag as well) — and one waiting for
        //    a subscriber stops waiting: for room in a ring or the pool it
        //    looks at closing_, for a connection the listener is told.
        //    (tcp_ is ours to read: listen() set it before we got here, and
        //    only we take it away, below.)
        closing_.store(true, std::memory_order_seq_cst);
        if (tcp_)
            tcp_->interrupt();

        // 1. Nobody brings us new peers or connections, or pings through the
        //    ones we have.  Each call returns only once its callback is not
        //    running; for the reactor that is what settle() is for.
        if (heartbeat_poller_)
        {
            detail::implOf(node_).ioThread().unregisterPoller(heartbeat_poller_);
            heartbeat_poller_ = 0;
        }
        if (tcp_registered_)
        {
            detail::implOf(node_).reactor().removeFd(tcp_->listenFd());
            detail::implOf(node_).ioThread().settle();
            tcp_registered_ = false;
        }
        unbind();

        // 2. A send() writing to the rings finishes; later ones find closing_.
        //    (The connections: below, under net_send_mutex_.)
        std::vector<ShmPeerPtr> send_peers;
        {
            std::lock_guard sending(shm_send_mutex_);
            send_peers.swap(send_peers_);
        }

        // 3. The rings and connections go.  The data pool stays for as long
        //    as loans share it.
        std::vector<ShmPeerPtr> shm_peers;
        {
            std::lock_guard lock(shm_peers_mutex_);
            shm_peers.swap(shm_peers_);
            shmPeersChanged();
        }
        send_peers.clear();
        shm_peers.clear();
        {
            std::lock_guard sending(net_send_mutex_);
            send_net_peers_.clear();
            tcp_.reset();
            tcp_in_use_.store(0, std::memory_order_release);
            self_.tcp_connections_.store(0, std::memory_order_release);
        }
        {
            std::lock_guard lock(net_peers_mutex_);
            net_peers_.clear();
            netPeersChanged();
        }
    }

    uint8_t PublisherBase::Remote::codecIndex(codec::EncodingId encoding) const
    {
        for (size_t i = 0; i < codecs_.size(); ++i)
            if (codecs_[i].id == encoding)
                return static_cast<uint8_t>(i);
        return 0; // not reached: the encoding was chosen from our own list
    }

    // ── Sending ──

    void PublisherBase::Remote::send(const void* msg, const detail::PoolLoan* loaned)
    {
        // Which encodings somebody takes right now.
        const uint8_t shm_use = shm_in_use_.load(std::memory_order_relaxed);
        const uint8_t net_use = net_in_use_.load(std::memory_order_relaxed) | tcp_in_use_.load(std::memory_order_relaxed);
        if ((shm_use | net_use) == 0)
            return;

        // Up to the mutexes below nothing here uses the node, or anything
        // disconnect() takes away: it may be running meanwhile (see closing_).

        // How large the message is in each of them.  Measured once per
        // encoding, and before anything is written: a codec may build the
        // bytes here and only copy them out below.
        std::array<uint32_t, codec::kMaxEncodings> sizes{};
        uint8_t  ready = 0;
        uint32_t largest = 0;
        for (size_t i = 0; i < codecs_.size(); ++i)
        {
            if (((shm_use | net_use) & (1u << i)) == 0)
                continue;
            const size_t size = codecs_[i].measure(msg);
            if (size > std::numeric_limits<uint32_t>::max()) // kCannotEncode included
            {
                // send() runs on whichever threads publish: one of them reports.
                if (unencodable_.first())
                {
                    detail::report(DiagnosticCode::MessageUnencodable, about(),
                                   "as " + codec::describe(codecs_[i].id) +
                                       (size == codec::kCannotEncode ? std::string() : ": larger than 4 GiB"));
                }
                continue;
            }
            sizes[i] = static_cast<uint32_t>(size);
            ready |= static_cast<uint8_t>(1u << i);
            largest = std::max(largest, sizes[i]);
        }
        // Every message has a number, whatever becomes of it: a subscriber
        // that does not get one sees the number jump.  One that is not sent
        // at all takes its number here; one that is sent takes it below, in
        // the order in which it is written (see there).
        if (ready == 0)
        {
            next_sequence_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        if (bandwidth_limiter_)
        {
            if (reliable_)
                bandwidth_limiter_->waitAndConsume(largest);
            else if (!bandwidth_limiter_->tryConsume(largest))
            {
                next_sequence_.fetch_add(1, std::memory_order_relaxed);
                return; // BestEffort: over the limit means dropped
            }
        }

        // One message, whatever it is written in: one number.
        transport::FrameHeader hdr;
        hdr.topic_hash = topic_hash_;
        hdr.publisher = publisher_tag_;

        auto headerFor = [&](size_t i)
        {
            transport::FrameHeader h = hdr;
            h.encoding = codecs_[i].id.value();
            h.payload_size = sizes[i];
            return h;
        };

        // Reliable: how long this publish may wait, for all the subscribers
        // it waits for together (PublisherQoS::max_blocking_time).
        const Clock::time_point deadline = reliable_ ? Clock::now() + opts_.qos.max_blocking_time : Clock::time_point{};

        // The number is taken with the first of the send mutexes held, and a
        // message going both ways takes the second before it lets go of the
        // first: so the numbers go into every ring and every connection in
        // order, however many threads publish.  (Taken before, two threads
        // could write 6 before 5, and the subscriber reported a loss that
        // was none.)
        const bool to_shm = (shm_use & ready) != 0;
        const bool to_net = (net_use & ready) != 0;
        std::unique_lock<std::mutex> net_sending;
        if (to_shm)
        {
            std::unique_lock sending(shm_send_mutex_);
            if (closing_.load(std::memory_order_relaxed))
                return;
            hdr.sequence = next_sequence_.fetch_add(1, std::memory_order_relaxed);
            shm_deadline_ = deadline;
            // Who to send to, as of now.  Discovery may change the list
            // meanwhile; our copy stays as it is until the end of the block.
            const std::vector<ShmPeerPtr>& peers = sendPeers();
            for (size_t i = 0; i < codecs_.size(); ++i)
            {
                if (((shm_use & ready) & (1u << i)) == 0)
                    continue;
                // A loaned message lies in the pool as the object it is:
                // that is its wire form in one encoding only.
                PoolBlock block{};
                const bool in_pool = loaned && codecs_[i].in_place;
                if (in_pool)
                    block = PoolBlock{loaned->payload, loaned->pool_offset};
                sendShm(peers, msg, headerFor(i), sizes[i], static_cast<uint8_t>(i), in_pool ? &block : nullptr);
            }
            letGoOfGone(peers);

            // The list changed meanwhile (discovery, or letGoOfGone()): those
            // who left are let go of now, not at the next message.
            if (shm_peers_version_.load(std::memory_order_seq_cst) !=
                send_peers_version_.load(std::memory_order_relaxed))
                refreshSendPeers();

            if (to_net)
                net_sending = std::unique_lock(net_send_mutex_); // before the rings' mutex goes
        }
        // A change that came after that look found the mutex taken, and left
        // it to us (see syncSendPeers()).
        if (shm_peers_version_.load(std::memory_order_seq_cst) !=
            send_peers_version_.load(std::memory_order_seq_cst)) [[unlikely]]
            syncSendPeers();

        if (to_net)
        {
            if (!net_sending)
            {
                net_sending = std::unique_lock(net_send_mutex_);
                if (!closing_.load(std::memory_order_relaxed))
                    hdr.sequence = next_sequence_.fetch_add(1, std::memory_order_relaxed);
            }
            if (closing_.load(std::memory_order_relaxed))
                return;
            // Where datagrams go, as of now (see send_net_peers_).
            if (const uint64_t version = net_peers_version_.load(std::memory_order_acquire);
                version != send_net_version_)
            {
                std::lock_guard lock(net_peers_mutex_);
                send_net_peers_ = net_peers_;
                send_net_version_ = net_peers_version_.load(std::memory_order_relaxed);
            }
            for (size_t i = 0; i < codecs_.size(); ++i)
                if ((net_use & ready) & (1u << i))
                    sendNet(msg, headerFor(i), sizes[i], static_cast<uint8_t>(i), deadline);
        }
    }

    // ═══════════════════════════════════════════════════════════════════
    //  PublisherBase
    // ═══════════════════════════════════════════════════════════════════

    PublisherBase::PublisherBase(Node* node, TopicSptr topic, const std::string& topic_name,
                                 detail::MessageType type, std::vector<codec::Codec> codecs,
                                 const PublisherOptions& opts)
        : node_(node), topic_(std::move(topic)), topic_name_(topic_name)
    {
        topic_->addWalker(&walking_);

        const Reach reach = std::min(node->reach(), opts.reach);
        if (reach >= Reach::Machine)
            remote_ = std::make_unique<Remote>(
                *this, *node, type, detail::offeredCodecs({node->name(), topic_name}, std::move(codecs), opts.encodings),
                opts, reach);
    }

    PublisherBase::~PublisherBase()
    {
        retire(); // the derived destructor has done so already
        topic_->removeWalker(&walking_);
    }

    size_t PublisherBase::intraProcessSubscriberCount() const
    {
        return stopped() ? 0 : topic_->subscriberCount();
    }

    size_t PublisherBase::interProcessSubscriberCount() const
    {
        if (stopped())
            return 0;
        return static_cast<size_t>(shm_peer_count_.load(std::memory_order_acquire)) +
               net_peer_count_.load(std::memory_order_acquire);
    }

    void PublisherBase::start()
    {
        // As a subscriber: one of a node that was stopped (Node::stop(), a
        // shutdown) is stopped from the start, and connects to nothing.
        detail::implOf(*node_).addPublisher(this);
        if (detail::implOf(*node_).stopped_.load(std::memory_order_acquire))
        {
            stop();
            return;
        }
        if (remote_)
            remote_->connect();
    }

    void PublisherBase::stop()
    {
        std::lock_guard stopping(stop_mutex_);
        if (stopped_.exchange(true, std::memory_order_seq_cst))
            return;

        // The node is alive here: it stops its publishers before it goes.
        if (remote_)
            remote_->disconnect();
    }

    PublisherBase::Walk::Walk(PublisherBase& pub) : pub_(pub)
    {
        TopicBase& topic = *pub.topic_;
        topic.gate_.enter(pub.walking_);
        const TopicBase::SubscriberList* list = topic.current_.load(std::memory_order_seq_cst);
        list_ = list->data();
        size_ = list->size();
    }

    PublisherBase::Walk::~Walk() { pub_.topic_->gate_.leave(pub_.walking_); }

    void PublisherBase::unpin()
    {
        if (pins_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            detail::lifetimeEvents().notifyAll(); // retire() may be waiting for the last one (and free us at once)
    }

    void PublisherBase::retire()
    {
        stop();
        {
            // The node may be on its way out on another thread at this moment.
            std::lock_guard links_lock(Node::Impl::links());
            if (node_)
                detail::implOf(*node_).removePublisher(this);
        }
        detail::lifetimeEvents().waitUntil([this] { return pins_.load(std::memory_order_acquire) == 0; });
        node_ = nullptr; // having left it, nobody else writes this any more
    }


    void PublisherBase::sendRemote(const void* msg, const detail::PoolLoan* loaned)
    {
        if (remote_)
            remote_->send(msg, loaned);
    }

    detail::PoolLoan PublisherBase::allocateLoan(size_t size, size_t alignment)
    {
        // The pool aligns blocks like BlockHeader; a stricter type goes elsewhere.
        if (!remote_ || alignment > alignof(transport::BlockHeader))
            return {};
        return remote_->allocateLoan(static_cast<uint32_t>(size));
    }

    bool PublisherBase::ownsLoan(const detail::PoolLoan& loan) const noexcept
    {
        return remote_ && remote_->owns(loan);
    }
}
