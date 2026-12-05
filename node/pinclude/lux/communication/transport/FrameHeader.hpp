#pragma once
#include <cstdint>

namespace lux::communication::transport
{
    static constexpr uint32_t kFrameMagic = 0x4C555846; // "LUXF"

    /// Bumped whenever the header below changes what its fields mean.
    /// 2: the payload's encoding is named in full (it used to be two flag bits).
    /// 3: the publisher and its own message number (they were a sequence
    ///    number of the sending process and an unused checksum).
    static constexpr uint16_t kFrameVersion = 3;

    /// Flags bits (the others are zero)
    ///   bit 5 : pooled — the payload is a PoolDescriptor (the message lies in the ShmDataPool)
    ///   bit 8 : Ping   — TCP heartbeat, publisher → subscriber, no payload
    ///   bit 9 : Pong   — its answer, subscriber → publisher, no payload
    static constexpr uint16_t kFlagPooled = 0x0020;
    static constexpr uint16_t kFlagPing   = 0x0100;
    static constexpr uint16_t kFlagPong   = 0x0200;

    /// What every message carries ahead of its payload (48 bytes): in a ring
    /// slot, a UDP datagram (or the message its fragments make up), a TCP
    /// stream.
    struct FrameHeader
    {
        uint32_t magic = kFrameMagic;     // 0x00
        uint16_t version = kFrameVersion; // 0x04
        uint16_t flags = 0;               // 0x06
        uint64_t topic_hash = 0;          // 0x08
        /// Which publisher sent it: its discovery::EndpointId::tag().
        uint64_t publisher = 0;           // 0x10
        /// Zero.  Kept so that the payload stays 16-byte aligned behind the header.
        uint64_t reserved = 0;            // 0x18
        uint32_t payload_size = 0;        // 0x20  (excludes this header)
        /// The publisher's own count of its messages, one more for each:
        /// a subscriber that sees it jump knows how many it missed.  Wraps.
        uint32_t sequence = 0;            // 0x24
        uint64_t encoding = 0;            // 0x28  codec::EncodingId of the payload
    };

    static_assert(sizeof(FrameHeader) == 48, "FrameHeader must be exactly 48 bytes");

    inline bool isPooled(const FrameHeader &h) { return (h.flags & kFlagPooled) != 0; }
    inline void setPooled(FrameHeader &h) { h.flags |= kFlagPooled; }
    inline bool isPing(const FrameHeader &h) { return (h.flags & kFlagPing) != 0; }
    inline bool isPong(const FrameHeader &h) { return (h.flags & kFlagPong) != 0; }

    /// A frame with no payload: Ping or Pong.
    inline FrameHeader makeControlFrame(uint16_t flag)
    {
        FrameHeader hdr{};
        hdr.flags = flag;
        hdr.payload_size = 0;
        return hdr;
    }

    inline bool isValidFrame(const FrameHeader &h)
    {
        return h.magic == kFrameMagic && h.version == kFrameVersion;
    }

} // namespace lux::communication::transport
