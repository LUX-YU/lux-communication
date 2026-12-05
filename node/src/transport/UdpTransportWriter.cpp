#include "lux/communication/transport/UdpTransportWriter.hpp"
#include "lux/communication/transport/FragmentHeader.hpp"
#include "lux/communication/transport/NetConstants.hpp"

#include <algorithm>

namespace lux::communication::transport
{
    UdpTransportWriter::UdpTransportWriter(platform::Ipv4Endpoint to) : to_(to)
    {
        sock_.open();
    }

    UdpTransportWriter::~UdpTransportWriter() { close(); }

    bool UdpTransportWriter::send(const FrameHeader &hdr, const void *payload, uint32_t payload_size)
    {
        if (sizeof(FrameHeader) + payload_size <= kMaxUdpPayload)
        {
            const platform::IoVec iov[2] = {{&hdr, sizeof(FrameHeader)}, {payload, payload_size}};
            return sock_.sendToV(iov, 2, to_) >= 0;
        }
        return sendFragments(hdr, payload, payload_size);
    }

    bool UdpTransportWriter::sendFragments(const FrameHeader &hdr, const void *payload, uint32_t payload_size)
    {
        // The message is the frame header followed by the payload; each
        // fragment carries the next kMaxFragPayload bytes of it, which may
        // take in the end of the header and the start of the payload.
        const size_t len = sizeof(FrameHeader) + payload_size;
        if (len > kMaxFragmentedMsgSize)
            return false;

        FragmentHeader fh{};
        fh.frag_magic = kFragmentMagic;
        fh.group_id = next_group_id_.fetch_add(1, std::memory_order_relaxed);
        fh.total_fragments = static_cast<uint16_t>((len + kMaxFragPayload - 1) / kMaxFragPayload);
        fh.total_msg_size = static_cast<uint32_t>(len);
        fh.topic_hash = hdr.topic_hash;

        const auto *head = reinterpret_cast<const uint8_t *>(&hdr);
        const auto *body = static_cast<const uint8_t *>(payload);
        size_t offset = 0;
        for (uint16_t i = 0; i < fh.total_fragments; ++i)
        {
            const size_t end = std::min(len, offset + kMaxFragPayload);
            fh.seq_in_group = i;

            platform::IoVec iov[3];
            int parts = 0;
            iov[parts++] = {&fh, sizeof(fh)};
            if (offset < sizeof(FrameHeader))
                iov[parts++] = {head + offset, std::min(end, sizeof(FrameHeader)) - offset};
            if (end > sizeof(FrameHeader))
            {
                const size_t from = std::max(offset, sizeof(FrameHeader)) - sizeof(FrameHeader);
                iov[parts++] = {body + from, end - sizeof(FrameHeader) - from};
            }
            if (sock_.sendToV(iov, parts, to_) < 0)
                return false;
            offset = end;
        }
        return true;
    }

    void UdpTransportWriter::close()
    {
        sock_.close();
    }

} // namespace lux::communication::transport
