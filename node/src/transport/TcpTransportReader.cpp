#include "lux/communication/transport/TcpTransportReader.hpp"
#include "lux/communication/transport/NetConstants.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

namespace lux::communication::transport
{

    TcpTransportReader::TcpTransportReader(
        platform::Ipv4Endpoint remote,
        uint64_t topic_hash, uint64_t type_hash,
        uint64_t receiver, uint64_t encoding)
        : remote_(remote),
          topic_hash_(topic_hash), type_hash_(type_hash), encoding_(encoding),
          receiver_(receiver)
    {
        header_buf_.reserve(sizeof(FrameHeader));
    }

    TcpTransportReader::~TcpTransportReader() { close(); }

    TcpTransportReader::TcpTransportReader(TcpTransportReader &&) noexcept = default;
    TcpTransportReader &TcpTransportReader::operator=(TcpTransportReader &&) noexcept = default;

    void TcpTransportReader::connectAsync(std::chrono::milliseconds timeout)
    {
        close();
        deadline_ = std::chrono::steady_clock::now() + timeout;
        response_got_ = 0;

        using Connecting = platform::TcpSocket::Connecting;
        switch (sock_.connectAsync(remote_))
        {
        case Connecting::InProgress:
            state_ = State::Connecting;
            break;
        case Connecting::Done:
            greet();
            break;
        case Connecting::Failed:
            fail();
            break;
        }
    }

    void TcpTransportReader::greet()
    {
        sock_.setNoDelay(true);
        sock_.setSendBufferSize(kTcpBufferSize);
        sock_.setRecvBufferSize(kTcpBufferSize);

        HandshakeRequest req{};
        req.topic_hash = topic_hash_;
        req.type_hash = type_hash_;
        req.encoding = encoding_;
        req.receiver = receiver_;

        // The first bytes on a connection that has just been made: the send
        // buffer is empty and takes all of them, or something is wrong.
        if (sock_.trySend(&req, sizeof(req)) != static_cast<int>(sizeof(req)))
            fail();
        else
            state_ = State::Greeting;
    }

    void TcpTransportReader::fail()
    {
        sock_.close();
        state_ = State::Failed;
    }

    TcpTransportReader::State TcpTransportReader::advance()
    {
        using Connecting = platform::TcpSocket::Connecting;

        if (state_ == State::Connecting)
        {
            switch (sock_.connectResult())
            {
            case Connecting::InProgress:
                break;
            case Connecting::Done:
                greet();
                break;
            case Connecting::Failed:
                fail();
                break;
            }
        }

        if (state_ == State::Greeting)
        {
            auto *bytes = reinterpret_cast<uint8_t *>(&response_);
            const int n = sock_.tryRecv(bytes + response_got_, sizeof(response_) - response_got_);
            if (n < 0)
            {
                fail(); // closed without an answer
            }
            else if (n > 0)
            {
                response_got_ += static_cast<size_t>(n);
                if (response_got_ == sizeof(response_))
                {
                    // (A refusal says why in reject_reason: for whoever reads the bytes.)
                    if (response_.magic == kHandshakeMagic && response_.version == kHandshakeVersion &&
                        response_.accepted == 1)
                    {
                        state_ = State::Connected;
                    }
                    else
                    {
                        fail();
                    }
                }
            }
            // n == 0: nothing yet
        }

        if ((state_ == State::Connecting || state_ == State::Greeting) &&
            std::chrono::steady_clock::now() > deadline_)
            fail();

        return state_;
    }

    void TcpTransportReader::onDataReady(FrameCallback cb)
    {
        // Read available data and feed the state machine; may invoke cb 0..N times.
        uint8_t tmp[8192];
        while (true)
        {
            const int n = sock_.tryRecv(tmp, sizeof(tmp));
            if (n < 0)
                state_ = State::Failed; // closed by the publisher, or broken
            if (n <= 0)
                break;


            size_t pos = 0;
            while (pos < static_cast<size_t>(n))
            {
                if (recv_state_ == RecvState::ReadingHeader)
                {
                    size_t need = sizeof(FrameHeader) - header_buf_.size();
                    size_t avail = static_cast<size_t>(n) - pos;
                    size_t take = std::min(need, avail);
                    header_buf_.insert(header_buf_.end(), tmp + pos, tmp + pos + take);
                    pos += take;

                    if (header_buf_.size() == sizeof(FrameHeader))
                    {
                        std::memcpy(&pending_hdr_, header_buf_.data(), sizeof(FrameHeader));
                        header_buf_.clear();

                        // A header that is not ours, or that announces more
                        // than any message may be: nothing after it on this
                        // stream can be trusted.
                        if (!isValidFrame(pending_hdr_) || pending_hdr_.payload_size > kMaxTcpMsgSize)
                        {
                            state_ = State::Failed;
                            return;
                        }

                        // ── Heartbeat: Ping → auto-reply Pong, skip callback ──
                        if (isPing(pending_hdr_))
                        {
                            sendPong();
                            // Ping is always payload_size == 0, stay in ReadingHeader.
                            continue;
                        }

                        // ── Ignore stray Pong frames (shouldn't happen on Reader) ──
                        if (isPong(pending_hdr_))
                        {
                            continue;
                        }

                        if (pending_hdr_.payload_size == 0)
                        {
                            // Zero-payload message
                            if (cb)
                                cb(pending_hdr_, nullptr, 0);
                            // Stay in ReadingHeader
                        }
                        else
                        {
                            // Room for what the header announces, but only so
                            // much on its word alone: the rest is added as the
                            // bytes arrive.
                            payload_buf_.clear();
                            payload_buf_.reserve(std::min(pending_hdr_.payload_size, kTcpReserveStep));
                            recv_state_ = RecvState::ReadingPayload;
                        }
                    }
                }
                else
                {
                    // ReadingPayload
                    size_t need = pending_hdr_.payload_size - payload_buf_.size();
                    size_t avail = static_cast<size_t>(n) - pos;
                    size_t take = std::min(need, avail);
                    payload_buf_.insert(payload_buf_.end(), tmp + pos, tmp + pos + take);
                    pos += take;

                    if (payload_buf_.size() == pending_hdr_.payload_size)
                    {
                        if (cb)
                            cb(pending_hdr_, payload_buf_.data(), pending_hdr_.payload_size);
                        payload_buf_.clear();
                        recv_state_ = RecvState::ReadingHeader;
                    }
                }
            }
        }
    }

    platform::socket_t TcpTransportReader::nativeFd() const
    {
        return sock_.nativeFd();
    }

    void TcpTransportReader::sendPong()
    {
        FrameHeader pong = makeControlFrame(kFlagPong);
        // Best effort: a Pong that cannot go now is one the publisher
        // misses; the next Ping asks again.
        (void)sock_.trySend(&pong, sizeof(pong));
    }

    void TcpTransportReader::close()
    {
        sock_.close();
        state_ = State::Idle;
        recv_state_ = RecvState::ReadingHeader;
        header_buf_.clear();
        payload_buf_.clear();
    }

} // namespace lux::communication::transport
