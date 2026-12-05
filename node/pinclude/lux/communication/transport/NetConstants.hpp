#pragma once
#include <cstddef>
#include <cstdint>

namespace lux::communication::transport
{
    /// IP + UDP header overhead (20 B IP + 8 B UDP).
    static constexpr uint32_t kIpUdpOverhead = 28;

    /// Maximum safe UDP payload to avoid IP fragmentation (Ethernet MTU 1500).
    static constexpr uint32_t kMaxUdpPayload = 1500 - kIpUdpOverhead; // 1472

    /// Maximum message size supported by UDP fragmentation (64 MB).
    static constexpr uint32_t kMaxFragmentedMsgSize = 64u * 1024u * 1024u;

    /// The most memory one reader holds in messages whose fragments have
    /// not all arrived.  A sender can make a reader set aside a whole
    /// message's worth with a single datagram, so this is what bounds it;
    /// beyond it an unfinished message is given up — the oldest of the
    /// topic that holds the most, so that a topic which floods the reader
    /// loses its own messages and not another topic's.
    static constexpr size_t kMaxPendingFragmentBytes = 2u * static_cast<size_t>(kMaxFragmentedMsgSize);

    /// The largest message a TCP frame may announce (1 GB).  A header that
    /// claims more is not ours, and the connection is closed.
    static constexpr uint32_t kMaxTcpMsgSize = 1024u * 1024u * 1024u;

    /// How much room a TCP reader sets aside on the word of a frame header
    /// alone; the rest is added as the bytes actually arrive.
    static constexpr uint32_t kTcpReserveStep = 4u * 1024u * 1024u;

    /// How long a Reliable publisher waits for a subscriber that is taking no
    /// data before it gives that subscriber up, so that one stuck machine
    /// does not hold the publisher for ever.
    static constexpr int kTcpSendStallMs = 5000;

    /// How long a TCP connection may take to be made and greeted: the
    /// subscriber gives the attempt up (and tries again later), the publisher
    /// drops a connection that has not sent its handshake by then.
    static constexpr int kHandshakeTimeoutMs = 3000;

    /// Fragment header size (bytes): sizeof(FragmentHeader), which checks it.
    static constexpr uint32_t kFragHeaderSize = 24;

    /// Maximum payload per fragment.
    static constexpr uint32_t kMaxFragPayload =
        kMaxUdpPayload - kFragHeaderSize; // ≈ 1448

    /// Default TCP send / recv buffer size.
    static constexpr int kTcpBufferSize = 2 * 1024 * 1024; // 2 MB

    /// Default UDP recv buffer size.
    static constexpr int kUdpRecvBufferSize = 4 * 1024 * 1024; // 4 MB

    /// How long the fragments of a message may take to all arrive (ms).
    static constexpr int kFragmentTimeoutMs = 200;

} // namespace lux::communication::transport
