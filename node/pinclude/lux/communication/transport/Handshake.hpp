#pragma once
#include <cstdint>

namespace lux::communication::transport
{
    /// Magic number for handshake messages — "LUXH".
    static constexpr uint32_t kHandshakeMagic = 0x4C555848;

    /// Bumped whenever the messages below change.  2: the request names the
    /// encoding the subscriber expects on this connection.  3: the subscriber
    /// is named by its endpoint tag, the response carries no sequence number.
    /// 4: the connection is for a receiving node (all its subscribers that
    /// take the encoding), named by its discovery::ReceiverId::tag().
    static constexpr uint32_t kHandshakeVersion = 4;

    /// Handshake request: Subscriber → Publisher (sent immediately after TCP connect).
    struct HandshakeRequest
    {
        uint32_t magic = kHandshakeMagic;
        uint32_t version = kHandshakeVersion;
        uint64_t topic_hash = 0;
        uint64_t type_hash = 0;
        /// codec::EncodingId of the frames the subscriber expects here: what
        /// it and the publisher settled on from each other's announcements.
        /// 0 = whatever the publisher sends.
        uint64_t encoding = 0;
        /// Who is asking: the receiving node, discovery::ReceiverId::tag().
        /// One connection per receiver and encoding: a second one replaces
        /// the first (it reconnected).
        uint64_t receiver = 0;
    };
    static_assert(sizeof(HandshakeRequest) == 40, "HandshakeRequest must be 40 bytes");

    /// Handshake response: Publisher → Subscriber.
    struct HandshakeResponse
    {
        uint32_t magic = kHandshakeMagic;
        uint32_t version = kHandshakeVersion;
        uint8_t accepted = 0;      ///< 1 = accepted, 0 = rejected
        uint8_t reject_reason = 0; ///< See HandshakeRejectReason
        uint16_t reserved = 0;
    };
    static_assert(sizeof(HandshakeResponse) == 12, "HandshakeResponse must be 12 bytes");

    enum class HandshakeRejectReason : uint8_t
    {
        Ok = 0,
        TypeMismatch = 1,
        TopicNotFound = 2,
        EncodingMismatch = 4, ///< the publisher does not send in the encoding asked for
    };

} // namespace lux::communication::transport
