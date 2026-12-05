#pragma once
#include <atomic>
#include <cstdint>

#include <lux/communication/platform/Ipv4.hpp>
#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/transport/FrameHeader.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::transport
{
    /// Sends message frames over UDP unicast to one subscriber.
    ///
    /// A frame that fits a datagram (FrameHeader + payload ≤ kMaxUdpPayload)
    /// goes as one; a larger one in fragments (FragmentHeader + a piece of
    /// it), which the subscriber's FragmentAssembler puts back together.
    /// Neither copies the payload.
    class LUX_COMMUNICATION_PUBLIC UdpTransportWriter
    {
    public:
        explicit UdpTransportWriter(platform::Ipv4Endpoint to);
        ~UdpTransportWriter();

        UdpTransportWriter(const UdpTransportWriter &) = delete;
        UdpTransportWriter &operator=(const UdpTransportWriter &) = delete;

        /// Send a complete message frame.  False when a datagram could not go.
        bool send(const FrameHeader &hdr, const void *payload, uint32_t payload_size);

        void close();

    private:
        bool sendFragments(const FrameHeader &hdr, const void *payload, uint32_t payload_size);

        platform::UdpSocket sock_;
        const platform::Ipv4Endpoint to_;
        std::atomic<uint32_t> next_group_id_{0};
    };

} // namespace lux::communication::transport
