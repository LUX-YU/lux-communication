#include <lux/communication/Inbox.hpp>

#include <algorithm>
#include <span>

#include <lux/communication/Domain.hpp>
#include <lux/communication/IoThread.hpp>
#include <lux/communication/NodeImpl.hpp>
#include <lux/communication/SubscriberBase.hpp>
#include <lux/communication/detail/Hash.hpp>
#include <lux/communication/discovery/DiscoveryService.hpp>
#include <lux/communication/platform/Process.hpp>
#include <lux/communication/transport/IoReactor.hpp>
#include <lux/communication/transport/ShmDataPool.hpp>
#include <lux/communication/transport/ShmNames.hpp>
#include <lux/communication/transport/ShmRingReader.hpp>
#include <lux/communication/transport/TcpTransportReader.hpp>
#include <lux/communication/transport/UdpTransportReader.hpp>

namespace lux::communication::detail
{
    Inbox::Link::Link() = default;
    Inbox::Link::~Link() = default;

    Inbox::Inbox(Node& node, std::string topic, uint64_t type_hash)
        : node_(node), node_name_(node.name()), topic_name_(std::move(topic)),
          topic_hash_(detail::fnv1a_64(topic_name_)), type_hash_(type_hash), domain_id_(node.domain().id()),
          receiver_tag_([&]
                        {
                            // The machine is the discovery service's; a node
                            // without one has no network links, and needs no tag.
                            discovery::MachineId machine{};
                            if (auto* ds = detail::implOf(node).discovery())
                                machine = ds->machine();
                            return discovery::ReceiverId{machine, platform::currentProcess(), node.index()}.tag();
                        }()),
          frames_(std::make_shared<FramePool>())
    {
    }

    Inbox::~Inbox()
    {
        // Every member has left by now, and each Link closed as its last one
        // did: there is nothing of ours on the reactor.
    }

    // ── Members ──

    void Inbox::attach(SubscriberBase& sub, std::vector<codec::Codec> codecs, bool networked)
    {
        std::lock_guard lock(mutex_);
        attached_.push_back(Attached{&sub, std::move(codecs), networked});
    }

    template <typename Which>
    void Inbox::drop(SubscriberBase& sub, Which&& which, std::vector<LinkPtr>& gone)
    {
        for (size_t i = 0; i < links_.size();)
        {
            Link& link = *links_[i];
            if (!which(link))
            {
                ++i;
                continue;
            }
            std::erase_if(link.members, [&](const Member& m) { return m.sub == &sub; });
            std::erase(link.subs, &sub);
            if (link.members.empty())
                gone.push_back(takeOut(link)); // links_[i] is the next one now
            else
                ++i;
        }
    }

    Inbox::Link& Inbox::join(SubscriberBase& sub, const discovery::TopicEndpoint& pub, const codec::Codec& codec,
                             bool shm)
    {
        const uint64_t tag = pub.id.tag();
        auto it = std::find_if(links_.begin(), links_.end(), [&](const LinkPtr& l)
                               { return l->pub_tag == tag && l->shm == shm && l->codec.id == codec.id; });
        Link* link;
        if (it != links_.end())
        {
            link = it->get();
            if (link->pub != pub.id)
            {
                // Made by a datagram before discovery told us whose it is.
                link->pub = pub.id;
                link->hostname = pub.hostname;
                link->unknown = false;
            }
        }
        else
        {
            auto made = std::make_unique<Link>();
            made->pub = pub.id;
            made->pub_tag = pub.id.tag();
            made->shm = shm;
            made->codec = codec;
            made->hostname = pub.hostname;
            link = made.get();
            links_.push_back(std::move(made));
        }

        if (std::none_of(link->members.begin(), link->members.end(), [&](const Member& m) { return m.sub == &sub; }))
        {
            // From here on: what went missing before it came is not its loss.
            link->members.push_back(Member{&sub, link->heard ? std::optional<uint32_t>(link->last) : std::nullopt});
            link->subs.push_back(&sub);
        }
        return *link;
    }

    void Inbox::shmFound(SubscriberBase& sub, const discovery::TopicEndpoint& pub, const codec::Codec& codec)
    {
        {
            std::lock_guard lock(mutex_);
            Link& link = join(sub, pub, codec, /*shm=*/true);
            // No ring yet: open it.  One the publisher let go of is the IO
            // thread's to read to the end and replace (pollRings()).  None
            // at all is routine — the publisher has not seen us yet, or is
            // still setting it up; it announces a change once the ring is
            // ready, which brings us back here.
            if (!link.reader)
                link.reader = openRing(link);
        }
        detail::implOf(node_).ioThread().wake(); // the ring may hold messages already
    }

    void Inbox::netFound(SubscriberBase& sub, const discovery::TopicEndpoint& pub, const codec::Codec& codec,
                         std::optional<platform::Ipv4Endpoint> at)
    {
        std::vector<LinkPtr> gone;
        {
            std::lock_guard lock(mutex_);
            // One encoding per publisher: a datagram may have put it on a
            // Link of another before discovery told it which (onDatagram()).
            const uint64_t tag = pub.id.tag();
            drop(sub, [&](const Link& l) { return !l.shm && l.pub_tag == tag && l.codec.id != codec.id; }, gone);

            // Connected, or on the way — or the publisher has no listener:
            // datagrams only.  Otherwise only started here.  This is a
            // discovery thread — or, while the subscriber is being created,
            // the caller's own — and neither may wait for a machine that
            // might not answer.  pollConnections() does the rest.
            Link& link = join(sub, pub, codec, /*shm=*/false);
            if (!link.tcp && at)
            {
                link.tcp = std::make_unique<transport::TcpTransportReader>(*at, topic_hash_, type_hash_,
                                                                           receiver_tag_, codec.id.value());
                link.tcp->connectAsync();
            }
        }
        finish(gone);
        detail::implOf(node_).ioThread().start();
        detail::implOf(node_).ioThread().wake(); // a connection to look after
    }

    void Inbox::lost(SubscriberBase& sub, const discovery::TopicEndpoint& pub, bool shm)
    {
        std::vector<LinkPtr> gone;
        {
            std::lock_guard lock(mutex_);
            const uint64_t tag = pub.id.tag();
            drop(sub, [&](const Link& l) { return l.pub_tag == tag && l.shm == shm; }, gone);
        }
        finish(gone);
    }

    void Inbox::leave(SubscriberBase& sub)
    {
        std::vector<LinkPtr> gone;
        {
            std::lock_guard lock(mutex_);
            std::erase_if(attached_, [&](const Attached& a) { return a.sub == &sub; });
            drop(sub, [](const Link&) { return true; }, gone);
        }
        finish(gone);
    }

    Inbox::LinkPtr Inbox::takeOut(Link& link)
    {
        auto it = std::find_if(links_.begin(), links_.end(), [&](const LinkPtr& l) { return l.get() == &link; });
        LinkPtr out = std::move(*it);
        links_.erase(it);

        // Nothing more is read from it.  For a ring: what its publisher
        // wrote since, or writes before it hears we left, is its to give
        // back (the data pool's blocks in it).
        out->closed = true;
        if (out->reader)
            out->reader->markGone();
        return out;
    }

    void Inbox::finish(std::vector<LinkPtr>& gone)
    {
        bool settle = false;
        for (auto& link : gone)
        {
            if (link->on_reactor)
            {
                detail::implOf(node_).reactor().removeFd(link->tcp->nativeFd());
                settle = true;
            }
        }
        if (settle)
            detail::implOf(node_).ioThread().settle(); // their callbacks are not running any more
        gone.clear();
    }

    // ── Shared memory ──

    std::unique_ptr<transport::ShmRingReader> Inbox::openRing(const Link& link)
    {
        // The publisher makes one ring per node and encoding, named after
        // both, so we know which one is ours without being told.
        auto ring = transport::ShmRingReader::open(transport::shmRingName(
            domain_id_, topic_hash_, link.pub.process, link.pub.index, platform::currentProcess().pid,
            node_.index(), link.codec.id.value()));
        if (ring)
        {
            if (ring->closed())
                return nullptr; // one the publisher has already let go of
            // A reader of this node may have let go of it a moment ago.  When
            // the publisher has taken back what was in it since, it is over:
            // the one that replaces it is found on a later look.
            if (!ring->markPresent())
                return nullptr;
            ring->advertiseWake(detail::implOf(node_).ioThread().wakeName());
            return std::make_unique<transport::ShmRingReader>(std::move(*ring));
        }

        // NotFound / InvalidHeader: not created yet, or still being set up.
        if (ring.error() != ShmError::NotFound && ring.error() != ShmError::InvalidHeader)
        {
            report(DiagnosticCode::ShmRingOpenFailed, about(),
                   "process " + std::to_string(link.pub.process.pid) + ": " + toString(ring.error()));
        }
        return nullptr;
    }

    bool Inbox::pollRings(bool& all_wake)
    {
        std::lock_guard lock(mutex_);
        size_t delivered = 0;
        for (auto& l : links_)
        {
            Link& link = *l;
            if (!link.shm || !link.reader)
                continue;

            // Sampled before draining, so everything the publisher wrote
            // before it closed the ring is certain to be read below.
            const bool closed = link.reader->closed();
            delivered += drain(link);
            if (!closed)
            {
                all_wake = all_wake && link.reader->writerWakes();
                continue;
            }

            // The publisher let go of this ring.  If it is reconnecting and
            // the new ring is already there, move to it; otherwise wait for
            // the change it announces (shmFound() opens it then).
            link.reader = openRing(link);
            if (link.reader)
                delivered += 1; // not a message, but a reason to come straight back
        }
        return delivered > 0;
    }

    size_t Inbox::drain(Link& link)
    {
        size_t delivered = 0;

        // `view` is an RAII handle: the slot goes back to the writer at the
        // end of each iteration, whichever way it exits, and `hdr` (which
        // points into the slot) stays valid until then.
        while (auto view = link.reader->acquireReadView())
        {
            ++delivered;
            if (view.size() < sizeof(transport::FrameHeader))
                continue;

            const auto* hdr = static_cast<const transport::FrameHeader*>(view.data());
            if (!transport::isValidFrame(*hdr))
                continue;

            // The header says how many bytes follow it; the slot says how many
            // there are.  Both come from another process, so they must agree.
            if (hdr->payload_size > view.size() - sizeof(*hdr))
                continue;

            const char* payload = static_cast<const char*>(view.data()) + sizeof(*hdr);

            // Inline: the message bytes follow the header in the slot.
            if (!transport::isPooled(*hdr))
            {
                deliver(link, *hdr, payload, hdr->payload_size, /*ordered=*/true);
                continue;
            }

            // Pooled: the slot carries a descriptor; the bytes live in this
            // publisher's data pool, on which we hold one reference.
            if (hdr->payload_size < sizeof(transport::PoolDescriptor))
                continue;
            const auto* desc = reinterpret_cast<const transport::PoolDescriptor*>(payload);

            ensurePool(link);
            if (!link.pool)
                continue;

            struct PoolRef // drops our reference on every exit path
            {
                transport::ShmDataPool& pool;
                uint64_t pool_offset;
                ~PoolRef() { pool.release(pool_offset); }
            } ref{*link.pool, desc->pool_offset};

            if (const void* bytes = link.pool->read(desc->pool_offset, desc->data_size))
                deliver(link, *hdr, bytes, desc->data_size, /*ordered=*/true);
        }
        return delivered;
    }

    void Inbox::ensurePool(Link& link)
    {
        if (link.pool || link.pool_failed)
            return;

        // Every publisher has a pool of its own; this is the one of the
        // publisher whose ring the descriptor arrived on.
        auto pool = transport::ShmDataPool::open(
            transport::shmPoolName(domain_id_, topic_hash_, link.pub.process, link.pub.index));
        if (pool)
        {
            link.pool = std::make_unique<transport::ShmDataPool>(std::move(*pool));
        }
        else if (pool.error() != ShmError::NotFound && pool.error() != ShmError::InvalidHeader)
        {
            // Not something a retry fixes; say so once instead of on every frame.
            link.pool_failed = true;
            report(DiagnosticCode::DataPoolOpenFailed, about(),
                   "process " + std::to_string(link.pub.process.pid) + ": " + toString(pool.error()));
        }
        // NotFound / InvalidHeader: retried on the next pooled frame.
    }

    // ── Network ──

    bool Inbox::onDatagram(const transport::FrameHeader& hdr, const void* payload, uint32_t size)
    {
        std::lock_guard lock(mutex_);
        for (auto& l : links_)
        {
            Link& link = *l;
            if (!link.shm && link.pub_tag == hdr.publisher && link.codec.id.value() == hdr.encoding)
            {
                if (link.unknown)
                    link.heard_ns = platform::steadyNowNs();
                deliver(link, hdr, payload, size, /*ordered=*/false);
                return true;
            }
        }

        // A publisher we have not heard of yet: it has heard of us (it sends
        // to our node), and discovery has yet to tell us — a moment on most
        // networks, longer where multicast is patchy (Android).  Its
        // datagrams are not dropped meanwhile: they go to the subscribers
        // here that reach other machines and take that encoding, on a Link
        // that discovery completes when it comes (join(), netFound()).
        auto made = std::make_unique<Link>();
        for (const Attached& a : attached_)
        {
            if (!a.networked)
                continue;
            for (const codec::Codec& c : a.codecs)
            {
                if (c.id.value() != hdr.encoding)
                    continue;
                made->codec = c;
                made->members.push_back(Member{a.sub, std::nullopt});
                made->subs.push_back(a.sub);
                break;
            }
        }
        if (made->members.empty())
            return false;
        made->pub_tag = hdr.publisher;
        made->shm = false;
        made->unknown = true;
        made->heard_ns = platform::steadyNowNs();
        Link& link = *made;
        links_.push_back(std::move(made));
        deliver(link, hdr, payload, size, /*ordered=*/false);
        return true;
    }

    std::chrono::microseconds Inbox::pollConnections(std::chrono::steady_clock::time_point now)
    {
        using State = transport::TcpTransportReader::State;
        using std::chrono::duration_cast;
        using std::chrono::microseconds;

        std::lock_guard lock(mutex_);
        microseconds next = IoThread::kNoHurry;
        const uint64_t now_ns = platform::steadyNowNs();

        // A Link a datagram made, whose publisher discovery has not told us
        // of in all this time, and nothing more from it: let go.  (It has
        // no connection and is on no reactor; should the publisher turn up
        // after all, its next datagram makes another.)
        std::erase_if(links_, [&](const LinkPtr& l)
                      { return l->unknown && now_ns - l->heard_ns > kUnknownPublisherIdleNs; });

        for (auto& l : links_)
        {
            Link& link = *l;

            // What has waited long enough is lost.
            if (!link.gaps.empty())
            {
                settleGaps(link, now_ns);
                if (!link.gaps.empty())
                    next = std::min(next, microseconds{(link.gaps.front().since_ns + kGapWaitNs - now_ns) / 1000 + 1});
            }

            if (!link.tcp)
                continue;

            // A connection that stood and was lost (the publisher closed it,
            // or sent what cannot be a frame) comes off the reactor — on
            // whose thread we are, so its callback is not running — and is
            // made again like one that never stood.
            if (link.on_reactor)
            {
                if (link.tcp->isConnected())
                    continue;
                detail::implOf(node_).reactor().removeFd(link.tcp->nativeFd());
                link.on_reactor = false;
                link.tcp->close();
                link.retry_at = now + link.retry_after;
            }

            State state = link.tcp->state();
            if (state == State::Idle || state == State::Failed)
            {
                if (now < link.retry_at)
                {
                    next = std::min(next, duration_cast<microseconds>(link.retry_at - now));
                    continue;
                }
                link.tcp->connectAsync();
            }

            state = link.tcp->advance();
            if (state == State::Connected)
            {
                watch(link);
                link.retry_after = kFirstRetry;
                link.connect_failed.rearm();
            }
            else if (state == State::Failed)
            {
                uint64_t again = 0;
                if (link.connect_failed.first(again))
                    report(DiagnosticCode::ConnectFailed, about(), link.hostname + WarnOnce::since(again));
                link.retry_at = now + link.retry_after;
                next = std::min(next, duration_cast<microseconds>(link.retry_after));
                link.retry_after = std::min(link.retry_after * 2, kLongestRetry);
            }
            else
            {
                next = std::min(next, kConnectPollPeriod);
            }
        }
        return next;
    }

    void Inbox::watch(Link& link)
    {
        Link* raw = &link;
        link.on_reactor = detail::implOf(node_).reactor().addFd(
            link.tcp->nativeFd(),
            [this, raw](platform::socket_t, uint8_t events)
            {
                std::lock_guard lock(mutex_);
                if (raw->closed)
                    return; // taken out; it comes off the reactor once we let go of the mutex
                // What arrived before an error is still there to be read,
                // and reading is how an orderly end is seen.  A connection
                // reset reports an error, and nothing to read may say so:
                // it is over all the same.  pollConnections() — next, on
                // this thread — takes it off the reactor and connects again.
                raw->tcp->onDataReady([this, raw](const transport::FrameHeader& hdr, const void* payload,
                                                  uint32_t size)
                                      {
                                          if (transport::isValidFrame(hdr) && hdr.topic_hash == topic_hash_)
                                              deliver(*raw, hdr, payload, size, /*ordered=*/false);
                                      });
                if (events & transport::IoReactor::Error)
                    raw->tcp->markBroken();
            });
    }

    // ── Delivery ──

    void Inbox::deliver(Link& link, const transport::FrameHeader& hdr, const void* bytes, size_t size, bool ordered)
    {
        if (link.members.empty())
            return;
        noteSequence(link, hdr, ordered);

        // A publisher sends a Link only what it settled on with us, so this
        // is one that has changed since (restarted as another build), or
        // something else on our port.
        if (hdr.encoding != link.codec.id.value())
        {
            if (link.unknown_encoding.first())
                report(DiagnosticCode::UnknownEncodingReceived, about(),
                       codec::describe(codec::EncodingId::fromValue(hdr.encoding)) +
                           "; ours: " + codec::describe(link.codec.id));
            return;
        }

        // Read once, for all of them (the members are of one message type).
        link.subs.front()->deliverShared(link.codec, bytes, size, std::span<SubscriberBase* const>(link.subs),
                                         *frames_);
    }

    void Inbox::noteSequence(Link& link, const transport::FrameHeader& hdr, bool ordered)
    {
        if (!link.heard)
        {
            // Where we came in: what was sent before is not ours to miss.
            link.heard = true;
            link.last = hdr.sequence;
            return;
        }

        const uint32_t ahead = hdr.sequence - link.last; // the numbers wrap
        if (ahead == 0)
            return; // the highest again
        if (ahead >= 0x8000'0000u)
        {
            // Behind the highest: one of a gap, late — or one heard already,
            // or one from before we came in, neither of which is in a gap.
            fillGap(link, hdr.sequence);
            return;
        }

        const uint32_t from = link.last + 1;
        link.last = hdr.sequence;
        if (ahead > 1)
        {
            if (ordered)
                lose(link, from, hdr.sequence - 1); // a ring keeps the order: they will not come
            else
                link.gaps.push_back(Gap{from, hdr.sequence - 1, platform::steadyNowNs()});
        }
        if (!link.gaps.empty())
            settleGaps(link, 0);
    }

    void Inbox::fillGap(Link& link, uint32_t seq)
    {
        for (auto it = link.gaps.begin(); it != link.gaps.end(); ++it)
        {
            Gap& g = *it;
            if (static_cast<uint32_t>(seq - g.first) > static_cast<uint32_t>(g.last - g.first))
                continue;
            if (g.first == g.last)
                link.gaps.erase(it);
            else if (seq == g.first)
                ++g.first;
            else if (seq == g.last)
                --g.last;
            else
            {
                const Gap rest{seq + 1, g.last, g.since_ns};
                g.last = seq - 1;
                link.gaps.insert(it + 1, rest);
            }
            return;
        }
    }

    void Inbox::settleGaps(Link& link, uint64_t now_ns)
    {
        // The gaps are in the order of their numbers, and so of their age:
        // the ones to settle are the first few.
        size_t done = 0;
        for (const Gap& g : link.gaps)
        {
            const bool passed   = static_cast<uint32_t>(link.last - g.last) > kGapWindow;
            const bool waited   = now_ns != 0 && now_ns - g.since_ns >= kGapWaitNs;
            const bool too_many = link.gaps.size() - done > kMaxGaps;
            if (!passed && !waited && !too_many)
                break;
            lose(link, g.first, g.last);
            ++done;
        }
        if (done > 0)
            link.gaps.erase(link.gaps.begin(), link.gaps.begin() + static_cast<std::ptrdiff_t>(done));
    }

    void Inbox::lose(Link& link, uint32_t first, uint32_t last)
    {
        for (const Member& m : link.members)
        {
            uint32_t from = first;
            if (m.since)
            {
                // Only what comes after it joined.
                const uint32_t after = *m.since + 1;
                if (static_cast<int32_t>(last - after) < 0)
                    continue; // all of it before
                if (static_cast<int32_t>(first - after) < 0)
                    from = after;
            }
            m.sub->noteLost(static_cast<uint64_t>(last - from) + 1);
        }
    }

    // ═══════════════════════════════════════════════════════════════════
    //  InboxTable
    // ═══════════════════════════════════════════════════════════════════

    InboxTable::InboxTable(Node& node) : node_(node) {}

    InboxTable::~InboxTable()
    {
        uint64_t poller;
        {
            std::lock_guard lock(mutex_);
            poller = std::exchange(poller_, 0);
        }
        if (poller)
            detail::implOf(node_).ioThread().unregisterPoller(poller);
        if (udp_registered_.exchange(false))
        {
            detail::implOf(node_).reactor().removeFd(udp_->nativeFd());
            detail::implOf(node_).ioThread().settle();
        }
        udp_.reset();
        cache_.clear();
    }

    std::shared_ptr<Inbox> InboxTable::inbox(const std::string& topic, uint64_t type_hash)
    {
        std::shared_ptr<Inbox> inbox;
        bool first = false;
        {
            std::lock_guard lock(mutex_);
            auto& slot = inboxes_[Key{detail::fnv1a_64(topic), type_hash}];
            inbox = slot.lock();
            if (!inbox)
            {
                inbox = std::make_shared<Inbox>(node_, topic, type_hash);
                slot = inbox;
                version_.fetch_add(1, std::memory_order_release);
            }
            first = poller_ == 0;
            if (first)
                poller_ = ~0ull; // ours to register, below
        }
        if (first)
        {
            const uint64_t handle = detail::implOf(node_).ioThread().registerPoller([this] { return poll(); });
            std::lock_guard lock(mutex_);
            poller_ = handle;
        }
        detail::implOf(node_).ioThread().wake(); // to take it into its cache
        return inbox;
    }

    void InboxTable::released()
    {
        {
            std::lock_guard lock(mutex_);
            version_.fetch_add(1, std::memory_order_release);
        }
        detail::implOf(node_).ioThread().wake();
    }

    uint16_t InboxTable::udpPort(About about)
    {
        std::unique_lock lock(mutex_);
        if (udp_)
            return udp_->localPort();
        if (udp_tried_)
            return 0;
        udp_tried_ = true;

        const auto& net = node_.options().network;
        auto udp = std::make_unique<transport::UdpTransportReader>(
            platform::Ipv4Endpoint{net.local_address, net.udp_port});
        if (!udp->isValid() || udp->localPort() == 0)
        {
            lock.unlock();
            report(DiagnosticCode::UdpSocketFailed, about, "UDP port " + std::to_string(net.udp_port));
            return 0;
        }
        if (net.udp_receive_buffer > 0)
            udp->setReceiveBuffer(static_cast<int>(net.udp_receive_buffer));
        udp_ = std::move(udp);
        const uint16_t port = udp_->localPort();
        lock.unlock();

        // Datagrams are read on the node's IO thread.
        auto* raw = udp_.get();
        const bool registered = detail::implOf(node_).reactor().addFd(
            raw->nativeFd(),
            [this, raw](platform::socket_t, uint8_t)
            {
                // Read in any case, an error reported or not: reading is
                // what clears a pending error (an ICMP "unreachable"), which
                // otherwise the reactor would report again at once, for ever.
                raw->pollOnce([this](const transport::FrameHeader& hdr, const void* payload, uint32_t size)
                              { onDatagram(hdr, payload, size); });
            });
        udp_registered_.store(registered, std::memory_order_release);
        detail::implOf(node_).ioThread().start();
        return port;
    }

    void InboxTable::refresh()
    {
        if (cache_version_ == version_.load(std::memory_order_acquire))
            return; // the usual case, for every datagram: no lock
        std::lock_guard lock(mutex_);
        cache_version_ = version_.load(std::memory_order_relaxed);
        cache_.clear();
        for (auto it = inboxes_.begin(); it != inboxes_.end();)
        {
            if (auto inbox = it->second.lock())
            {
                cache_.push_back(std::move(inbox));
                ++it;
            }
            else
            {
                it = inboxes_.erase(it);
            }
        }
    }

    void InboxTable::onDatagram(const transport::FrameHeader& hdr, const void* payload, uint32_t size)
    {
        if (!transport::isValidFrame(hdr))
            return;
        refresh();
        for (const auto& inbox : cache_)
            if (inbox->topicHash() == hdr.topic_hash && inbox->onDatagram(hdr, payload, size))
                return;
        // Nobody's: a publisher we have not heard of (yet), or one that has gone.
    }

    std::chrono::microseconds InboxTable::poll()
    {
        refresh();

        // The shared_ptr cache is ours: an inbox let go of by its last
        // subscriber goes here, on the IO thread, with nothing left in it.
        bool read = false;
        bool all_wake = true; // every writer wakes the IO thread when it writes
        const auto now = std::chrono::steady_clock::now();
        std::chrono::microseconds next = IoThread::kNoHurry;
        for (const auto& inbox : cache_)
        {
            read = inbox->pollRings(all_wake) || read;
            next = std::min(next, inbox->pollConnections(now));
        }

        // Fragments of datagrams that never completed are thrown away now and then.
        if (udp_registered_.load(std::memory_order_acquire))
        {
            if (now >= next_gc_)
            {
                udp_->gc();
                next_gc_ = now + std::chrono::milliseconds{100};
            }
            next = std::min(next, std::chrono::duration_cast<std::chrono::microseconds>(next_gc_ - now));
        }

        if (read)
            return std::chrono::microseconds{0};
        // Nothing to do until a writer wakes us — or, for a ring whose
        // writer cannot, until it is time to look again.
        if (!all_wake)
            next = std::min(next, detail::implOf(node_).ioThread().pollInterval());
        return next;
    }
}
