#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/transport/Handshake.hpp>
#include <lux/communication/transport/NetConstants.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::transport
{
    /// TCP transport reader: connects to a remote Publisher, performs a handshake,
    /// and receives message frames using a simple state machine.
    ///
    /// Connecting never has to block: connectAsync() starts it and advance()
    /// carries it forward a step at a time, so the thread that drives it (a
    /// node's IO thread) keeps serving everything else while a publisher that
    /// cannot be reached is being waited for.
    class LUX_COMMUNICATION_PUBLIC TcpTransportReader
    {
    public:
        /// @param remote       Where the publisher listens.
        /// @param topic_hash   Topic hash for the handshake.
        /// @param type_hash    Type hash for the handshake.
        /// @param receiver     The receiving node's discovery::ReceiverId::tag().
        /// @param encoding     The encoding (codec::EncodingId value) the
        ///                     publisher is asked to send in; 0 = whichever it sends.
        TcpTransportReader(platform::Ipv4Endpoint remote,
                           uint64_t topic_hash, uint64_t type_hash,
                           uint64_t receiver, uint64_t encoding = 0);
        ~TcpTransportReader();

        TcpTransportReader(TcpTransportReader &&) noexcept;
        TcpTransportReader &operator=(TcpTransportReader &&) noexcept;

        TcpTransportReader(const TcpTransportReader &) = delete;
        TcpTransportReader &operator=(const TcpTransportReader &) = delete;

        /// How far the connection has got.
        enum class State
        {
            Idle,       ///< not started, or closed
            Connecting, ///< waiting for the TCP connection to be made
            Greeting,   ///< handshake sent, waiting for the publisher's answer
            Connected,  ///< accepted: frames may arrive
            Failed,     ///< unreachable, refused, too slow, or lost later on
        };

        static constexpr std::chrono::milliseconds kConnectTimeout{kHandshakeTimeoutMs};

        /// Start connecting and return at once.  The attempt fails by itself
        /// when it is not decided within @p timeout.
        void connectAsync(std::chrono::milliseconds timeout = kConnectTimeout);

        /// One step of connecting and of the handshake, without waiting.
        /// Call it now and then until it says Connected or Failed.
        State advance();

        /// Callback type for delivering a complete frame.
        using FrameCallback = std::function<void(const FrameHeader &hdr,
                                                 const void *payload,
                                                 uint32_t payload_size)>;

        /// Called by the Reactor when the TCP socket is readable.
        /// Buffers partial reads internally and delivers complete frames via @p cb.
        /// Control frames (Ping) are handled internally: a Pong reply is sent
        /// and the frame is NOT forwarded to @p cb.
        void onDataReady(FrameCallback cb);

        /// Get the native fd for Reactor registration.
        platform::socket_t nativeFd() const;

        State state() const { return state_; }
        bool isConnected() const { return state_ == State::Connected; }

        /// The connection is broken (the reactor reported an error on it):
        /// from now on Failed.  The socket stays open until close(), so that
        /// it can still be taken off the reactor by its fd.
        void markBroken()
        {
            if (state_ != State::Idle)
                state_ = State::Failed;
        }

        void close();

    private:
        /// The TCP connection stands: send the handshake request.
        void greet();
        /// Close, and remember that it did not work out.
        void fail();

        /// Send a Pong control frame back to the Publisher.
        void sendPong();

        enum class RecvState
        {
            ReadingHeader,
            ReadingPayload
        };

        platform::TcpSocket sock_;
        platform::Ipv4Endpoint remote_;
        uint64_t topic_hash_;
        uint64_t type_hash_;
        uint64_t encoding_;
        uint64_t receiver_;

        State state_ = State::Idle;
        std::chrono::steady_clock::time_point deadline_{}; ///< of the attempt under way
        HandshakeResponse response_{};                      ///< as much of it as has arrived
        size_t response_got_ = 0;

        RecvState recv_state_ = RecvState::ReadingHeader;
        std::vector<uint8_t> header_buf_;  // accumulates FrameHeader bytes
        std::vector<uint8_t> payload_buf_; // accumulates payload bytes
        FrameHeader pending_hdr_{};

    };

} // namespace lux::communication::transport
