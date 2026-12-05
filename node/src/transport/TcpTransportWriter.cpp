#include "lux/communication/transport/TcpTransportWriter.hpp"
#include "lux/communication/transport/NetConstants.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace lux::communication::transport
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
        using std::chrono::milliseconds;

        /// How often poll() wants to be called while it has something under way.
        constexpr std::chrono::microseconds kBusyPollPeriod{1000};
        /// And when it has nothing: the caller's own schedule decides.
        constexpr std::chrono::microseconds kIdlePollPeriod{200'000};
    }

    TcpTransportWriter::TcpTransportWriter(platform::Ipv4Endpoint local, uint64_t topic_hash, uint64_t type_hash)
        : topic_hash_(topic_hash), type_hash_(type_hash), local_(local)
    {
    }

    TcpTransportWriter::~TcpTransportWriter() { close(); }

    bool TcpTransportWriter::startListening()
    {
        return listener_.listen(local_);
    }

    // ═══════════════════════════════════════════════════════════════════
    //  Accepting
    // ═══════════════════════════════════════════════════════════════════

    void TcpTransportWriter::onAcceptReady()
    {
        // The listener does not block: when a connection that was waiting is
        // gone by the time it is taken, nothing is, and the IO thread goes on.
        std::vector<ConnectionPtr> taken;
        for (auto client = listener_.accept(); client.isValid(); client = listener_.accept())
        {
            client.setNoDelay(true);
            client.setSendBufferSize(kTcpBufferSize);
            client.setRecvBufferSize(kTcpBufferSize);

            auto conn = std::make_unique<Connection>();
            conn->sock = std::move(client); // non-blocking: nothing we do with it waits for the other side
            conn->greet_by = Clock::now() + milliseconds{kHandshakeTimeoutMs};
            taken.push_back(std::move(conn));
        }
        if (taken.empty())
            return;

        {
            std::lock_guard lock(pending_mutex_);
            for (auto &conn : taken)
                pending_.push_back(std::move(conn));
            greetPending(); // their requests are usually here already
        }

        // To the senders now, unless a send() is waiting for a subscriber:
        // then when it is done (it, or the next poll(), takes them).
        std::unique_lock senders(conn_mutex_, std::try_to_lock);
        if (senders)
            adoptGreeted();
    }

    void TcpTransportWriter::adoptGreeted()
    {
        {
            std::lock_guard lock(pending_mutex_);
            if (greeted_.empty())
                return;
            for (auto &conn : greeted_)
            {
                if (conn->receiver != 0)
                    std::erase_if(connections_, [&](const ConnectionPtr &old)
                                  { return old->receiver == conn->receiver && old->encoding == conn->encoding; });
                connections_.push_back(std::move(conn));
            }
            greeted_.clear();
        }
        connectionsChanged();
    }

    void TcpTransportWriter::connectionsChanged()
    {
        uint8_t in_use = 0;
        std::vector<uint64_t> tags;
        tags.reserve(connections_.size());
        for (const auto &conn : connections_)
        {
            tags.push_back(conn->receiver);
            if (encodings_.empty())
            {
                in_use |= 1u;
                continue;
            }
            for (size_t i = 0; i < encodings_.size() && i < 8; ++i)
                if (encodings_[i] == conn->encoding)
                    in_use |= static_cast<uint8_t>(1u << i);
        }
        {
            std::lock_guard lock(tags_mutex_);
            tags_.swap(tags);
        }
        in_use_.store(in_use, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_acq_rel);
    }

    std::vector<uint64_t> TcpTransportWriter::receivers() const
    {
        std::lock_guard lock(tags_mutex_);
        return tags_;
    }

    void TcpTransportWriter::greetPending()
    {
        const auto now = Clock::now();
        for (auto it = pending_.begin(); it != pending_.end();)
        {
            Connection &conn = **it;
            auto *bytes = reinterpret_cast<uint8_t *>(&conn.request);
            const int n = conn.sock.tryRecv(bytes + conn.request_got, sizeof(conn.request) - conn.request_got);
            if (n > 0)
                conn.request_got += static_cast<size_t>(n);

            if (conn.request_got == sizeof(conn.request))
            {
                if (answer(conn))
                {
                    conn.receiver = conn.request.receiver;
                    conn.encoding = conn.request.encoding;
                    conn.last_alive = now;
                    greeted_.push_back(std::move(*it));
                }
                it = pending_.erase(it);
            }
            else if (n < 0 || now > conn.greet_by)
            {
                it = pending_.erase(it); // closed, or never said who it is
            }
            else
            {
                ++it;
            }
        }
    }

    bool TcpTransportWriter::answer(Connection &conn)
    {
        const HandshakeRequest &req = conn.request;
        if (req.magic != kHandshakeMagic || req.version != kHandshakeVersion)
            return false; // not one of ours: no answer either

        HandshakeResponse resp{};
        if (req.topic_hash != topic_hash_)
            resp.reject_reason = static_cast<uint8_t>(HandshakeRejectReason::TopicNotFound);
        else if (req.type_hash != type_hash_)
            resp.reject_reason = static_cast<uint8_t>(HandshakeRejectReason::TypeMismatch);
        else if (!encodings_.empty() &&
                 std::find(encodings_.begin(), encodings_.end(), req.encoding) == encodings_.end())
            resp.reject_reason = static_cast<uint8_t>(HandshakeRejectReason::EncodingMismatch);
        else
            resp.accepted = 1;

        // The first bytes we send on this connection: they fit its empty
        // buffer, or something is wrong with it.
        const bool sent = conn.sock.trySend(&resp, sizeof(resp)) == static_cast<int>(sizeof(resp));
        return sent && resp.accepted;
    }

    // ═══════════════════════════════════════════════════════════════════
    //  Sending
    // ═══════════════════════════════════════════════════════════════════

    uint32_t TcpTransportWriter::send(const FrameHeader &hdr, const void *payload,
                                      uint32_t payload_size, Delivery delivery, Deadline deadline)
    {
        // One deadline for all of them: a publish waits so long, however
        // many subscribers it waits for.
        if (delivery == Delivery::BestEffort)
            deadline = Clock::now();
        else if (deadline == Deadline{})
            deadline = Clock::now() + reliable_patience_;

        std::lock_guard lock(conn_mutex_);
        adoptGreeted();
        uint32_t taken = 0;
        bool dropped = false;
        for (auto it = connections_.begin(); it != connections_.end();)
        {
            // Not for those that asked for another encoding of the message.
            if (!encodings_.empty() && (*it)->encoding != hdr.encoding)
            {
                ++it;
                continue;
            }

            switch (write(**it, hdr, payload, payload_size, delivery, deadline))
            {
            case Wrote::Yes:
                ++taken;
                ++it;
                break;
            case Wrote::Skipped:
                ++it;
                break;
            case Wrote::Broken:
                it = connections_.erase(it);
                dropped = true;
                break;
            }
        }
        if (dropped)
            connectionsChanged();
        return taken;
    }

    TcpTransportWriter::Wrote TcpTransportWriter::write(
        Connection &conn, const FrameHeader &hdr, const void *payload,
        uint32_t payload_size, Delivery delivery, Deadline deadline)
    {
        // A frame is a run of bytes on the stream: the one before must be
        // out completely before this one may begin.
        if (!flush(conn, deadline))
            return Wrote::Broken;
        if (conn.hasTail())
            return delivery == Delivery::Reliable ? Wrote::Broken   // took nothing until the deadline
                                                  : Wrote::Skipped; // behind: this frame passes it by

        const auto *head = reinterpret_cast<const uint8_t *>(&hdr);
        const auto *body = static_cast<const uint8_t *>(payload);
        const size_t total = sizeof(FrameHeader) + payload_size;
        size_t done = 0;

        while (done < total)
        {
            // What is left, as header and payload.
            platform::IoVec iov[2];
            int parts = 0;
            if (done < sizeof(FrameHeader))
                iov[parts++] = {head + done, sizeof(FrameHeader) - done};
            if (payload_size != 0)
            {
                const size_t body_done = done > sizeof(FrameHeader) ? done - sizeof(FrameHeader) : 0;
                iov[parts++] = {body + body_done, payload_size - body_done};
            }

            const int n = conn.sock.trySendV(iov, parts);
            if (n < 0)
                return Wrote::Broken;
            if (n > 0)
            {
                done += static_cast<size_t>(n);
                conn.last_alive = Clock::now();
                continue;
            }

            // The subscriber's buffers are full.
            if (delivery == Delivery::Reliable)
            {
                if (!waitRoom(conn, deadline))
                    return Wrote::Broken;
                continue;
            }
            if (done == 0)
                return Wrote::Skipped; // nothing of it written: it can be left out cleanly

            // Begun, so it has to be finished — but not by waiting.  The
            // rest is kept and goes out as the subscriber makes room.
            conn.tail.clear();
            conn.tail_sent = 0;
            if (done < sizeof(FrameHeader))
                conn.tail.insert(conn.tail.end(), head + done, head + sizeof(FrameHeader));
            if (payload_size != 0)
            {
                const size_t body_done = done > sizeof(FrameHeader) ? done - sizeof(FrameHeader) : 0;
                conn.tail.insert(conn.tail.end(), body + body_done, body + payload_size);
            }
            return Wrote::Yes;
        }
        return Wrote::Yes;
    }

    bool TcpTransportWriter::flush(Connection &conn, Deadline deadline)
    {
        while (conn.hasTail())
        {
            const int n = conn.sock.trySend(conn.tail.data() + conn.tail_sent, conn.tail.size() - conn.tail_sent);
            if (n < 0)
                return false;
            if (n > 0)
            {
                conn.tail_sent += static_cast<size_t>(n);
                conn.last_alive = Clock::now();
                continue;
            }
            if (!waitRoom(conn, deadline))
                return true; // still behind; the caller sees hasTail()
        }
        conn.tail.clear();
        conn.tail_sent = 0;
        return true;
    }

    bool TcpTransportWriter::waitRoom(Connection &conn, Deadline deadline)
    {
        // Short steps, each looking whether the publisher is stopping.
        constexpr milliseconds kStep{20};
        for (;;)
        {
            if (interrupted_.load(std::memory_order_acquire))
                return false;
            const auto left = std::chrono::duration_cast<milliseconds>(deadline - Clock::now());
            if (left.count() <= 0)
                return false;
            if (conn.sock.waitWritable(std::min(left, kStep)))
                return true;
        }
    }

    std::chrono::microseconds TcpTransportWriter::poll()
    {
        // Handshakes go on whatever the senders are doing.
        bool greeting = false;
        {
            std::lock_guard lock(pending_mutex_);
            greetPending();
            greeting = !pending_.empty() || !greeted_.empty();
        }

        // A send that is waiting for a Reliable subscriber holds the lock;
        // the IO thread has other things to do than to wait behind it.
        std::unique_lock lock(conn_mutex_, std::try_to_lock);
        if (!lock)
            return kBusyPollPeriod;
        adoptGreeted();

        bool tails = false;
        bool dropped = false;
        for (auto it = connections_.begin(); it != connections_.end();)
        {
            if (!flush(**it, Clock::now()))
            {
                it = connections_.erase(it);
                dropped = true;
                continue;
            }
            tails = tails || (*it)->hasTail();
            ++it;
        }
        if (dropped)
            connectionsChanged();
        return (tails || greeting) ? kBusyPollPeriod : kIdlePollPeriod;
    }

    platform::socket_t TcpTransportWriter::listenFd() const
    {
        return listener_.nativeFd();
    }

    uint16_t TcpTransportWriter::listeningPort() const
    {
        return listener_.localPort();
    }

    size_t TcpTransportWriter::connectionCount() const
    {
        std::lock_guard lock(conn_mutex_);
        std::lock_guard greeting(pending_mutex_);
        return connections_.size() + greeted_.size();
    }

    size_t TcpTransportWriter::pendingCount() const
    {
        std::lock_guard lock(pending_mutex_);
        return pending_.size();
    }

    // ═══════════════════════════════════════════════════════════════════
    //  Heartbeat  (Ping / Pong)
    // ═══════════════════════════════════════════════════════════════════

    void TcpTransportWriter::sendPingAll()
    {
        const FrameHeader ping = makeControlFrame(kFlagPing);

        std::unique_lock lock(conn_mutex_, std::try_to_lock);
        if (!lock)
            return; // a send is under way: its subscribers are being written to as we speak

        if (std::erase_if(connections_, [&](const ConnectionPtr &conn)
                          { return write(*conn, ping, nullptr, 0, Delivery::BestEffort, Clock::now()) == Wrote::Broken; }))
            connectionsChanged();
    }

    void TcpTransportWriter::recvPongAll()
    {
        std::unique_lock lock(conn_mutex_, std::try_to_lock);
        if (!lock)
            return;

        for (auto &conn : connections_)
        {
            // Non-blocking recv: try to read FrameHeader-sized chunks.
            FrameHeader hdr{};
            while (true)
            {
                const int n = conn->sock.tryRecv(&hdr, sizeof(hdr));
                if (n <= 0)
                    break; // nothing more, or an end the next send will meet
                if (n == sizeof(FrameHeader) && isValidFrame(hdr) && isPong(hdr))
                    conn->last_alive = Clock::now();
                // Any other partial/garbage data is discarded — the Publisher
                // socket should only ever receive Pong frames from the Subscriber.
            }
        }
    }

    size_t TcpTransportWriter::gcDeadConnections(milliseconds timeout)
    {
        std::unique_lock lock(conn_mutex_, std::try_to_lock);
        if (!lock)
            return 0;

        const auto now = Clock::now();
        const size_t dead = std::erase_if(connections_, [&](const ConnectionPtr &c)
                                          { return now - c->last_alive > timeout; });
        if (dead)
            connectionsChanged();
        return dead;
    }

    void TcpTransportWriter::close()
    {
        interrupt(); // a send() waiting for a subscriber lets go of the mutex
        {
            std::lock_guard lock(conn_mutex_);
            connections_.clear();
            connectionsChanged();
        }
        {
            std::lock_guard lock(pending_mutex_);
            pending_.clear();
            greeted_.clear();
        }
        listener_.close();
    }

} // namespace lux::communication::transport
