/// PublisherBase::Remote, shared memory: the rings to the nodes on this
/// machine, the data pool, and waiting for readers (see PublisherRemote.hpp).
#include <lux/communication/PublisherRemote.hpp>

namespace lux::communication
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        /// Waiting for a reader in another process to make room: yield at
        /// first, then nap, and every so often ask whether the reader's
        /// process is still there.
        class RoomWait
        {
        public:
            /// @p give_up: the send()'s deadline, shared by all its waits.
            explicit RoomWait(Clock::time_point give_up)
                : start_(Clock::now()), now_(start_), give_up_(give_up), check_at_(start_ + kFirstCheck)
            {
            }

            /// Let the reader run for a moment.
            void pause()
            {
                if (now_ - start_ < kYieldFor)
                    std::this_thread::yield();
                else
                    std::this_thread::sleep_for(kNap);
                now_ = Clock::now();
            }

            /// Time to ask whether the reader's process is still there?
            bool checkDue()
            {
                if (now_ < check_at_)
                    return false;
                check_at_ = now_ + kCheckEvery;
                return true;
            }

            bool expired() const { return now_ >= give_up_; }

        private:
            // A reader that is merely busy makes room within microseconds or
            // a few milliseconds; asking about its process is a system call.
            static constexpr std::chrono::milliseconds kYieldFor{2};
            static constexpr std::chrono::milliseconds kNap{1};
            static constexpr std::chrono::milliseconds kFirstCheck{1};
            static constexpr std::chrono::milliseconds kCheckEvery{10};

            Clock::time_point start_, now_, give_up_, check_at_;
        };

        /// Give back the pool references in what @p ring's reader never read.
        void giveBackUnread(const transport::ShmRingWriter& ring, transport::ShmDataPool& pool)
        {
            ring.forEachUnread([&](const void* payload, uint32_t size)
                               {
                if (size < sizeof(transport::FrameHeader) + sizeof(transport::PoolDescriptor))
                    return;
                transport::FrameHeader hdr;
                std::memcpy(&hdr, payload, sizeof(hdr));
                if (!transport::isValidFrame(hdr) || !transport::isPooled(hdr))
                    return;
                transport::PoolDescriptor desc;
                std::memcpy(&desc, static_cast<const char*>(payload) + sizeof(hdr), sizeof(desc));
                pool.release(desc.pool_offset); });
        }
    }

    PublisherBase::Remote::ShmPeer::~ShmPeer()
    {
        // Off the list.  When that is because it reads no more — it said so
        // (unsubscribed), or its process ended — nobody else gives back what
        // is left in its ring.  (A reader that is still reading reads what
        // is there, closed ring or not: those references are its to give
        // back.)  Nothing is written to the ring any more: whatever send()
        // had it is done with it.
        //
        // A reader that said it reads no more may be coming back this very
        // moment (its node has a subscriber again, and finds this ring not
        // closed yet): takeBack() and its markPresent() settle between them
        // which of the two it is, so that nothing is given back twice.
        // (A ring made again in its object since is the new writer's to look after.)
        if (!gone && pool && writer && !writer->superseded() &&
            (writer->takeBack() || !platform::processAlive(receiver.process)))
            giveBackUnread(*writer, *pool);
    }

    void PublisherBase::Remote::ShmPeer::giveUp()
    {
        if (gone)
            return;
        gone = true;
        if (pool && writer)
            giveBackUnread(*writer, *pool);
    }

    std::string PublisherBase::Remote::describe(const ShmPeer& peer)
    {
        return "process " + std::to_string(peer.receiver.process.pid) + ", node " +
               std::to_string(peer.receiver.node);
    }

    void PublisherBase::Remote::shmPeersChanged()
    {
        uint8_t in_use = 0;
        for (const auto& p : shm_peers_)
            in_use |= static_cast<uint8_t>(1u << p->codec);
        shm_in_use_.store(in_use, std::memory_order_release);
        size_t members = 0;
        for (const auto& p : shm_peers_)
            members += p->members.size();
        self_.shm_peer_count_.store(static_cast<uint32_t>(members), std::memory_order_release);
        shm_peers_version_.fetch_add(1, std::memory_order_seq_cst);
    }

    void PublisherBase::Remote::shmPeerFound(const discovery::TopicEndpoint& peer, codec::EncodingId encoding)
    {
        const auto receiver = discovery::ReceiverId::of(peer.id, peer.node);
        const uint8_t codec = codecIndex(encoding);
        {
            std::lock_guard lock(shm_peers_mutex_);
            for (const auto& p : shm_peers_)
            {
                if (p->receiver != receiver || p->codec != codec)
                    continue;
                // Its node has the ring already, and reads it for this one too.
                if (std::find(p->members.begin(), p->members.end(), peer.id) == p->members.end())
                {
                    p->members.push_back(peer.id);
                    shmPeersChanged();
                }
                return;
            }

            // One ring per node and encoding.  The subscribers derive the
            // same name on their side, so the name itself is never sent.
            const std::string ring_name =
                transport::shmRingName(domain_id_, topic_hash_, self_id_.process, self_id_.index,
                                       peer.id.process.pid, peer.node, encoding.value());
            auto ring = transport::ShmRingWriter::create(
                ring_name, opts_.shm.ring_slot_count, opts_.shm.ring_slot_size);
            if (!ring)
            {
                detail::report(DiagnosticCode::ShmRingCreateFailed, about(),
                               describePeer(peer) + ": " + toString(ring.error()));
                return; // that subscriber stays unconnected
            }
            auto channel = std::make_shared<ShmPeer>(receiver, codec,
                                                     std::make_unique<transport::ShmRingWriter>(std::move(*ring)));
            channel->members.push_back(peer.id);
            shm_peers_.push_back(std::move(channel));
            shmPeersChanged();
        }

        // The ring exists now: tell subscribers so the node it is for
        // opens it (it may have looked before we got here).
        detail::implOf(node_).discovery()->notifyUpdated(self_id_);
    }

    void PublisherBase::Remote::shmPeerLost(const discovery::TopicEndpoint& peer)
    {
        // Let go of outside the lock: the last reference may look into the
        // ring (see ~ShmPeer).
        std::vector<ShmPeerPtr> gone;
        {
            std::lock_guard lock(shm_peers_mutex_);
            for (auto it = shm_peers_.begin(); it != shm_peers_.end();)
            {
                auto& members = (*it)->members;
                std::erase(members, peer.id);
                if (members.empty())
                {
                    // The last of its node's subscribers: the ring goes.
                    (*it)->left.store(true, std::memory_order_relaxed);
                    gone.push_back(std::move(*it));
                    it = shm_peers_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            shmPeersChanged();
        }
        // send() holds them too, until it sees the change.
        syncSendPeers();
    }

    const std::vector<PublisherBase::Remote::ShmPeerPtr>& PublisherBase::Remote::sendPeers()
    {
        if (shm_peers_version_.load(std::memory_order_acquire) != send_peers_version_.load(std::memory_order_relaxed))
            refreshSendPeers();
        return send_peers_;
    }

    void PublisherBase::Remote::refreshSendPeers()
    {
        std::vector<ShmPeerPtr> old = std::move(send_peers_);
        send_peers_.clear();
        {
            std::lock_guard lock(shm_peers_mutex_);
            // After disconnect() has taken them, a late refresh takes none.
            if (!closing_.load(std::memory_order_relaxed))
                send_peers_ = shm_peers_;
            send_peers_version_.store(shm_peers_version_.load(std::memory_order_relaxed), std::memory_order_seq_cst);
        }
    }

    void PublisherBase::Remote::syncSendPeers()
    {
        // A send() under way does it itself before it lets go of the mutex,
        // and looks again after: whichever of us comes last sees the change.
        // (Should try_lock() fail with nobody holding the mutex, which it
        // may, the next send() or disconnect() lets go of them.)
        std::unique_lock sending(shm_send_mutex_, std::try_to_lock);
        if (sending)
            refreshSendPeers();
    }

    void PublisherBase::Remote::letGoOfGone(const std::vector<ShmPeerPtr>& peers)
    {
        if (std::none_of(peers.begin(), peers.end(), [](const ShmPeerPtr& p) { return p->gone; }))
            return;
        {
            std::lock_guard lock(shm_peers_mutex_);
            std::erase_if(shm_peers_, [](const ShmPeerPtr& p) { return p->gone; });
            shmPeersChanged();
        }
        for (const auto& p : peers)
            if (p->gone)
                detail::report(DiagnosticCode::SubscriberProcessEnded, about(), describe(*p));
    }

    void PublisherBase::Remote::sendShm(const std::vector<ShmPeerPtr>& peers, const void* msg,
                                        const transport::FrameHeader& hdr, uint32_t wire_size, uint8_t codec,
                                        const PoolBlock* loaned)
    {
        // A loaned message already lies in the pool.
        if (loaned)
        {
            sendShmPooled(peers, hdr, wire_size, *loaned, codec);
            return;
        }

        const auto readers = std::count_if(peers.begin(), peers.end(), [codec](const ShmPeerPtr& p)
                                           { return p->codec == codec && !p->gone; });
        if (readers == 0)
            return; // they left since send() looked

        // Where do the bytes go?  Into each subscriber's ring slot when they
        // fit one and copying is cheap (a small message, or a single reader).
        // Otherwise once into the data pool, with a reference in every ring.
        const bool fits_slot = wire_size <= max_inline_size_;
        const bool worth_sharing = readers > 1 && wire_size >= transport::kPoolThreshold;

        if (!fits_slot || worth_sharing)
        {
            ensureDataPool();
            if (data_pool_)
            {
                // One reference is ours while we hand the block out.
                const PoolBlock block = acquireBlock(peers, wire_size);
                if (block.payload)
                {
                    too_large_.rearm(); // the pool has room
                    if (codecs_[codec].write(msg, block.payload, wire_size))
                        sendShmPooled(peers, hdr, wire_size, block, codec);
                    data_pool_->release(block.pool_offset);
                    return;
                }
            }

            // No pool, or it is full.  A message that fits a slot can still
            // be copied; one that does not has nowhere to go.
            if (!fits_slot)
            {
                uint64_t again = 0;
                if (too_large_.first(again))
                {
                    detail::report(DiagnosticCode::MessageTooLarge, about(),
                                   std::to_string(wire_size) + " bytes; raise shm.pool_size or "
                                                               "shm.ring_slot_size" + detail::WarnOnce::since(again));
                }
                return;
            }
        }

        sendShmInline(peers, msg, hdr, wire_size, codec);
    }

    void* PublisherBase::Remote::acquireSlot(ShmPeer& peer)
    {
        if (peer.gone || peer.left.load(std::memory_order_relaxed))
            return nullptr;
        if (void* slot = peer.writer->acquireSlot())
        {
            peer.stalled = false; // it made room: from now on it is waited for again
            peer.stall.rearm();
            return slot;
        }
        if (!reliable_ || peer.stalled)
            return nullptr; // BestEffort drops; a subscriber given up is skipped until it has room

        // Reliable: wait for the reader, for as long as it is there.
        RoomWait wait(shm_deadline_);
        for (;;)
        {
            wait.pause();
            if (void* slot = peer.writer->acquireSlot())
                return slot;
            if (peer.left.load(std::memory_order_relaxed))
                return nullptr; // it unsubscribed: it stopped reading before it said so
            if (closing_.load(std::memory_order_relaxed))
                return nullptr; // the publisher is stopping: nothing more is sent
            if (peer.writer->superseded())
                return nullptr; // its ring was made again for a peer found again: that one is sent to
            if (wait.checkDue() && !platform::processAlive(peer.receiver.process))
            {
                peer.giveUp(); // send() takes it off the list
                return nullptr;
            }
            if (wait.expired())
            {
                peer.stalled = true;
                uint64_t again = 0;
                if (peer.stall.first(again))
                {
                    detail::report(DiagnosticCode::SubscriberStalled, about(),
                                   describe(peer) + ", " + std::to_string(opts_.qos.max_blocking_time.count()) +
                                       " ms" + detail::WarnOnce::since(again));
                }
                return nullptr;
            }
        }
    }

    PoolBlock PublisherBase::Remote::acquireBlock(const std::vector<ShmPeerPtr>& peers, uint32_t size)
    {
        PoolBlock block = data_pool_->allocate(size, 1);
        if (block.payload)
        {
            pool_stalled_ = false;
            pool_stall_.rearm();
            return block;
        }
        if (!reliable_ || pool_stalled_)
            return block; // BestEffort falls back, or drops, when the pool is full

        // Reliable: readers give blocks back as they read.  One whose
        // process has ended never will; what it held is given back here.
        RoomWait wait(shm_deadline_);
        for (;;)
        {
            wait.pause();
            block = data_pool_->allocate(size, 1);
            if (block.payload)
                return block;
            if (closing_.load(std::memory_order_relaxed))
                return block; // none: the publisher is stopping
            if (wait.checkDue())
            {
                for (const auto& p : peers)
                    if (!p->gone && !platform::processAlive(p->receiver.process))
                        p->giveUp(); // send() takes it off the list
            }
            if (std::all_of(peers.begin(), peers.end(), [](const ShmPeerPtr& p)
                            { return p->gone || p->left.load(std::memory_order_relaxed); }))
                return block; // none: nobody left to send it to
            if (wait.expired())
            {
                pool_stalled_ = true;
                uint64_t again = 0;
                if (pool_stall_.first(again))
                {
                    detail::report(DiagnosticCode::DataPoolStalled, about(),
                                   std::to_string(size) + " bytes wanted, " +
                                       std::to_string(opts_.qos.max_blocking_time.count()) + " ms" +
                                       detail::WarnOnce::since(again));
                }
                return block; // none
            }
        }
    }


    void PublisherBase::Remote::sendShmInline(const std::vector<ShmPeerPtr>& peers, const void* msg,
                                              const transport::FrameHeader& hdr, uint32_t wire_size,
                                              uint8_t codec)
    {
        for (const auto& p : peers)
        {
            ShmPeer& peer = *p;
            if (peer.codec != codec)
                continue;
            void* slot = acquireSlot(peer);
            if (!slot)
                continue; // no room: this subscriber misses the message (and sees so by its number)

            std::memcpy(slot, &hdr, sizeof(hdr));
            char* payload = static_cast<char*>(slot) + sizeof(hdr);
            if (!codecs_[codec].write(msg, payload, wire_size))
            {
                continue; // the codec refused: send nothing (the slot is not committed)
            }
            peer.writer->commitSlot(static_cast<uint32_t>(sizeof(hdr) + wire_size));
        }
    }

    void PublisherBase::Remote::sendShmPooled(const std::vector<ShmPeerPtr>& peers,
                                              const transport::FrameHeader& hdr, uint32_t wire_size,
                                              const PoolBlock& block, uint8_t codec)
    {
        transport::PoolDescriptor desc;
        desc.pool_offset = block.pool_offset;
        desc.data_size = wire_size;

        // In the slot the header is followed by the descriptor, not the bytes.
        transport::FrameHeader pooled = hdr;
        pooled.payload_size = sizeof(desc);
        transport::setPooled(pooled);
        if (max_inline_size_ < sizeof(desc))
            return; // slots too small to carry even a reference

        for (const auto& p : peers)
        {
            ShmPeer& peer = *p;
            if (peer.codec != codec)
                continue;
            void* slot = acquireSlot(peer);
            if (!slot)
                continue; // no room: this subscriber misses the message (and sees so by its number)

            // The reader's reference, taken before the reader can see the slot.
            data_pool_->retain(block.pool_offset);
            if (!peer.pool)
                peer.pool = data_pool_; // where to give it back to, should the reader die

            std::memcpy(slot, &pooled, sizeof(pooled));
            std::memcpy(static_cast<char*>(slot) + sizeof(pooled), &desc, sizeof(desc));
            peer.writer->commitSlot(static_cast<uint32_t>(sizeof(pooled) + sizeof(desc)));
        }
    }

    void PublisherBase::Remote::ensureDataPool()
    {
        if (data_pool_ || data_pool_failed_)
            return;

        auto pool = transport::ShmDataPool::create(
            transport::shmPoolName(domain_id_, topic_hash_, self_id_.process, self_id_.index),
            opts_.shm.pool_size, 4096, opts_.shm.huge_pages);
        if (pool)
        {
            data_pool_ = std::make_shared<transport::ShmDataPool>(std::move(*pool));
        }
        else
        {
            // Tried once; from now on messages are copied into each ring.
            data_pool_failed_ = true;
            detail::report(DiagnosticCode::DataPoolCreateFailed, about(), toString(pool.error()));
        }
    }

    detail::PoolLoan PublisherBase::Remote::allocateLoan(uint32_t size)
    {
        // Worth it only when a subscriber in another process takes the
        // message as the object's own bytes: for everybody else it is
        // written out anyway.
        if (in_place_codec_ < 0 ||
            (shm_in_use_.load(std::memory_order_relaxed) & (1u << in_place_codec_)) == 0)
            return {};

        std::lock_guard lock(shm_send_mutex_); // serialises allocate()
        if (closing_.load(std::memory_order_relaxed))
            return {};
        ensureDataPool();
        if (!data_pool_)
            return {};
        const PoolBlock block = data_pool_->allocate(size, 1);
        if (!block.payload)
            return {};
        return detail::PoolLoan(data_pool_, block.payload, block.pool_offset);
    }
}
