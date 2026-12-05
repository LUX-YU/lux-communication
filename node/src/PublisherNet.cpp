/// PublisherBase::Remote, network: the TCP listener nodes on other machines
/// connect to, and the datagrams sent to them (see PublisherRemote.hpp).
#include <lux/communication/PublisherRemote.hpp>

namespace lux::communication
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
    }

    uint16_t PublisherBase::Remote::listen()
    {
        auto tcp = std::make_unique<transport::TcpTransportWriter>(
            platform::Ipv4Endpoint{node_.options().network.local_address, opts_.network.tcp_port}, topic_hash_, type_hash_);
        tcp->setReliablePatience(opts_.qos.max_blocking_time);
        {
            // A connection is for one encoding: the one its subscriber
            // settled on with us, which it names when it connects.
            std::vector<uint64_t> ours;
            for (const auto& c : codecs_)
                ours.push_back(c.id.value());
            tcp->setEncodings(std::move(ours));
        }
        if (!tcp->startListening())
        {
            detail::report(DiagnosticCode::TcpListenFailed, about(), "TCP port " + std::to_string(opts_.network.tcp_port));
            return 0;
        }
        const uint16_t announced = tcp->listeningPort();

        // Connections are accepted on the node's IO thread.
        tcp_registered_ = detail::implOf(node_).reactor().addFd(
            tcp->listenFd(),
            [raw = tcp.get()](platform::socket_t, uint8_t)
            {
                // Accepting in any case: it takes what is waiting, and an
                // error left alone would be reported again at once, for ever.
                raw->onAcceptReady();
            });
        {
            std::lock_guard lock(net_send_mutex_);
            tcp_ = std::move(tcp);
        }

        heartbeat_poller_ = detail::implOf(node_).ioThread().registerPoller([this] { return heartbeat(); }); // starts and wakes the IO thread
        return announced;
    }

    std::chrono::microseconds PublisherBase::Remote::heartbeat()
    {
        using std::chrono::duration_cast;
        using std::chrono::microseconds;

        // The listener is ours from listen() until disconnect(), which takes
        // this poller away first.
        //
        // Every round: handshakes under way, and frames a slow subscriber
        // took only part of.
        microseconds next = tcp_->poll();
        if (const uint64_t generation = tcp_->generation(); generation != tcp_seen_generation_)
        {
            tcp_seen_generation_ = generation;
            tcp_in_use_.store(tcp_->encodingsInUse(), std::memory_order_release);
            self_.tcp_connections_.store(static_cast<uint32_t>(tcp_->receivers().size()), std::memory_order_release);
        }

        // Now and then: are the subscribers still there?
        const auto& nopts = node_.options();
        const auto interval = nopts.network.heartbeat_interval;
        if (interval.count() <= 0)
            return next;
        const auto now = std::chrono::steady_clock::now();
        if (now - last_ping_ >= interval)
        {
            last_ping_ = now;
            tcp_->recvPongAll();
            tcp_->sendPingAll();
            tcp_->gcDeadConnections(nopts.network.heartbeat_timeout);
        }
        return std::min(next, std::max(duration_cast<microseconds>(interval - (now - last_ping_)), microseconds{1000}));
    }


    void PublisherBase::Remote::netPeersChanged()
    {
        uint8_t in_use = 0;
        for (const auto& p : net_peers_)
            in_use |= static_cast<uint8_t>(1u << p->codec);
        net_in_use_.store(in_use, std::memory_order_release);
        size_t members = 0;
        for (const auto& p : net_peers_)
            members += p->members.size();
        self_.net_peer_count_.store(static_cast<uint32_t>(members), std::memory_order_release);
        net_peers_version_.fetch_add(1, std::memory_order_release);
    }

    void PublisherBase::Remote::netPeerFound(const discovery::TopicEndpoint& peer, codec::EncodingId encoding,
                                             std::optional<platform::Ipv4Endpoint> at)
    {
        const auto receiver = discovery::ReceiverId::of(peer.id, peer.node);
        const uint8_t codec = codecIndex(encoding);

        // Not the mutex a send() holds while it waits: discovery goes on.
        std::lock_guard lock(net_peers_mutex_);
        for (auto& p : net_peers_)
        {
            if (p->receiver != receiver || p->codec != codec)
                continue;
            const bool member = std::find(p->members.begin(), p->members.end(), peer.id) != p->members.end();
            if (!p->udp && at)
            {
                // The node has a datagram socket after all: a channel that has
                // one replaces this one (send() may be holding it).
                auto with_udp = std::make_shared<NetPeer>(
                    NetPeer{receiver, codec, std::make_unique<transport::UdpTransportWriter>(*at), p->members});
                if (!member)
                    with_udp->members.push_back(peer.id);
                p = std::move(with_udp);
                netPeersChanged();
            }
            else if (!member)
            {
                p->members.push_back(peer.id);
                netPeersChanged();
            }
            return;
        }
        net_peers_.push_back(std::make_shared<NetPeer>(NetPeer{
            receiver, codec, at ? std::make_unique<transport::UdpTransportWriter>(*at) : nullptr, {peer.id}}));
        netPeersChanged();
    }

    void PublisherBase::Remote::netPeerLost(const discovery::TopicEndpoint& peer)
    {
        // send() may still hold its copy of it; it is just a socket address,
        // and the next send() sees the change.
        std::lock_guard lock(net_peers_mutex_);
        for (auto& p : net_peers_)
            std::erase(p->members, peer.id);
        std::erase_if(net_peers_, [](const std::shared_ptr<NetPeer>& p) { return p->members.empty(); });
        netPeersChanged();
    }

    void PublisherBase::Remote::sendNet(const void* msg, const transport::FrameHeader& hdr,
                                        uint32_t wire_size, uint8_t codec, Clock::time_point deadline)
    {
        // Written once, sent to everybody who takes this encoding.
        thread_local std::vector<char> buf;
        buf.resize(wire_size);
        if (!codecs_[codec].write(msg, buf.data(), wire_size))
            return;

        // Datagrams for what fits them comfortably; the TCP connections the
        // subscribers made to us for large messages, and for every message
        // of a Reliable publisher.
        if (reliable_ || wire_size >= opts_.network.large_message_threshold)
        {
            if (tcp_)
            {
                using Delivery = transport::TcpTransportWriter::Delivery;
                tcp_->send(hdr, buf.data(), wire_size, reliable_ ? Delivery::Reliable : Delivery::BestEffort,
                           deadline);
            }
            return;
        }
        for (auto& peer : send_net_peers_)
            if (peer->codec == codec && peer->udp)
                peer->udp->send(hdr, buf.data(), wire_size);
    }
}
