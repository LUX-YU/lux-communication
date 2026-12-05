#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/transport/Handshake.hpp>
#include <lux/communication/transport/NetConstants.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::transport
{
    /// TCP transport writer: listens for incoming subscriber connections,
    /// performs the handshake, and sends frames to all connected clients.
    ///
    /// Nothing here waits for a subscriber unless it is asked to.  The sockets
    /// are non-blocking: a handshake is completed by poll() as its bytes
    /// arrive, and a subscriber that takes data more slowly than it is sent
    /// costs the others nothing — what happens to its frames is the caller's
    /// choice, see Delivery.
    class LUX_COMMUNICATION_PUBLIC TcpTransportWriter
    {
    public:
        /// @param local       Where to listen (address any: every interface;
        ///                    port 0: a free one).
        /// @param topic_hash  For handshake validation.
        /// @param type_hash   For type-safety check.
        TcpTransportWriter(platform::Ipv4Endpoint local, uint64_t topic_hash, uint64_t type_hash);
        ~TcpTransportWriter();

        /// The encodings the publisher sends in (codec::EncodingId values).
        /// A subscriber asks for one of them in its handshake, is refused
        /// when the publisher has no such encoding, and from then on gets
        /// the frames of that encoding and no others.
        ///
        /// Left unset, the writer does not tell encodings apart: everybody
        /// is accepted and gets every frame.  To be called before
        /// startListening().
        void setEncodings(std::vector<uint64_t> encodings) { encodings_ = std::move(encodings); }

        /// How long a Reliable frame waits for a subscriber that takes
        /// nothing before that subscriber is given up (see Delivery).
        /// Default kTcpSendStallMs.  To be called before frames are sent.
        void setReliablePatience(std::chrono::milliseconds patience) { reliable_patience_ = patience; }

        TcpTransportWriter(const TcpTransportWriter &) = delete;
        TcpTransportWriter &operator=(const TcpTransportWriter &) = delete;

        /// Start listening for subscriber connections.
        bool startListening();

        /// Called when the listen socket has pending connections (e.g. from
        /// the Reactor): takes them, and as much of their handshakes as has
        /// arrived.  Does not wait for the rest — poll() finishes them —
        /// nor for a send() that is waiting for a subscriber: a connection
        /// greeted meanwhile joins the others when that send is done.
        void onAcceptReady();

        /// What to do with a frame a subscriber cannot take right now (its
        /// connection's buffers are full: it reads more slowly than we send).
        enum class Delivery
        {
            /// Leave that subscriber out of this frame; the others get it.
            /// The publisher never waits.
            BestEffort,
            /// Wait for the subscribers to catch up, until the deadline of
            /// the send() (by default the reliable patience from its start,
            /// setReliablePatience()) — one deadline for all of them, not one
            /// each.  One that has not taken the frame by then is given up.
            Reliable,
        };

        using Deadline = std::chrono::steady_clock::time_point;

        /// Send a frame to all connected subscribers — of those that asked
        /// for the frame's encoding, when encodings are told apart.
        /// @param deadline  Reliable: until when to wait for them; default
        ///                  (a zero time point) the reliable patience from now.
        /// @return How many of them it went to, or is on its way to.
        uint32_t send(const FrameHeader &hdr, const void *payload, uint32_t payload_size,
                      Delivery delivery = Delivery::BestEffort, Deadline deadline = {});

        /// Make every wait of send() end now, and those of later calls at
        /// once: the publisher is stopping.  The subscribers waited for are
        /// given up.  For good.
        void interrupt() { interrupted_.store(true, std::memory_order_release); }

        /// Housekeeping, to be called now and then (the node's IO thread
        /// does): finish the handshakes under way, and push out the rest of
        /// frames that subscribers could only take in part.  Returns how soon
        /// it wants to be called again.
        std::chrono::microseconds poll();

        /// Access the listen socket fd (for Reactor registration).
        platform::socket_t listenFd() const;

        /// Get the actual listening port (useful when bind_port was 0).
        uint16_t listeningPort() const;

        /// Number of subscribers connected and greeted.
        size_t connectionCount() const;

        /// Number of connections whose handshake is still under way.
        size_t pendingCount() const;

        /// Which encodings the connected subscribers take: bit i for
        /// setEncodings()[i] (bit 0 for all of them when encodings are not
        /// told apart).  Kept up to date as connections come and go; cheap,
        /// from any thread.
        uint8_t encodingsInUse() const { return in_use_.load(std::memory_order_acquire); }
        /// Counts the changes to the connected subscribers.
        uint64_t generation() const { return generation_.load(std::memory_order_acquire); }
        /// The connected receivers (their discovery::ReceiverId::tag()), one
        /// per connection.  Never waits for a send().
        std::vector<uint64_t> receivers() const;

        // ── Heartbeat (Ping / Pong) ──

        /// Send a Ping control frame to every connection that can take one
        /// now.  (One in the middle of a frame cannot: that it is taking
        /// data shows it is alive just as well.)
        void sendPingAll();

        /// Non-blocking: try to recv Pong frames from all connections.
        void recvPongAll();

        /// Remove connections that have shown no sign of life — a Pong, or
        /// data taken — for longer than @p timeout.
        /// @return Number of connections removed.
        size_t gcDeadConnections(std::chrono::milliseconds timeout);

        void close();

    private:
        struct Connection
        {
            platform::TcpSocket sock;
            uint64_t receiver = 0;   ///< its discovery::ReceiverId::tag()
            uint64_t encoding = 0;   ///< what it asked for (see setEncodings)
            std::chrono::steady_clock::time_point last_alive; ///< a Pong, or bytes it took

            /// The rest of a frame that was begun and could not be finished.
            /// Until it is out, nothing else may be written to this stream.
            std::vector<uint8_t> tail;
            size_t tail_sent = 0;

            // Until the handshake is done:
            HandshakeRequest request{};
            size_t request_got = 0;
            std::chrono::steady_clock::time_point greet_by{};

            bool hasTail() const { return tail_sent < tail.size(); }
        };
        using ConnectionPtr = std::unique_ptr<Connection>;

        enum class Wrote
        {
            Yes,     ///< all of it, or all of it sooner or later (see Connection::tail)
            Skipped, ///< none of it: the subscriber is behind
            Broken,  ///< the connection is of no use any more
        };

        /// Write one frame to @p conn.  With conn_mutex_ held.
        Wrote write(Connection &conn, const FrameHeader &hdr, const void *payload,
                    uint32_t payload_size, Delivery delivery, Deadline deadline);
        /// Write what is left of the frame before.  Waits until @p deadline
        /// for the subscriber.  False when the connection is broken.
        bool flush(Connection &conn, Deadline deadline);
        /// Wait until @p conn can take bytes again, in short steps that look
        /// at interrupt().  False when @p deadline passed or it was interrupted.
        bool waitRoom(Connection &conn, Deadline deadline);
        /// Carry the handshakes under way forward.  With pending_mutex_ held.
        void greetPending();
        /// The connections greeted since, to the senders; each replaces one
        /// of the same receiver and encoding (it reconnected, and the old
        /// connection may not have been seen to break yet).  With
        /// conn_mutex_ held.
        void adoptGreeted();
        /// connections_ changed: bring encodingsInUse() and receivers() up
        /// to date.  With conn_mutex_ held.
        void connectionsChanged();
        /// What the request in @p conn deserves; sends the answer.  True when
        /// the subscriber was accepted.
        bool answer(Connection &conn);

        platform::TcpListener listener_;
        uint64_t topic_hash_;
        uint64_t type_hash_;
        std::vector<uint64_t> encodings_; ///< empty: not told apart
        platform::Ipv4Endpoint local_;
        /// Greeted: frames go to these.  send() holds the mutex while it
        /// waits for a subscriber; the IO thread only ever tries it.
        std::vector<ConnectionPtr> connections_;
        mutable std::mutex conn_mutex_;
        /// Accepted, handshake under way; and greeted, not yet with the
        /// senders.  Never held for long: the IO thread takes it.
        std::vector<ConnectionPtr> pending_;
        std::vector<ConnectionPtr> greeted_;
        mutable std::mutex pending_mutex_;
        std::chrono::milliseconds reliable_patience_{kTcpSendStallMs};
        std::atomic<bool> interrupted_{false};

        // What connections_ holds, for other threads (connectionsChanged()).
        std::atomic<uint8_t>  in_use_{0};
        std::atomic<uint64_t> generation_{0};
        mutable std::mutex    tags_mutex_;
        std::vector<uint64_t> tags_;
    };

} // namespace lux::communication::transport
