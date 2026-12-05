#pragma once
/// What the transport tests do in one call, and the library never does: it
/// takes each of these in steps, from the thread that has the time for it
/// (the node's IO thread, a publisher's send).  So they are here, written
/// with the steps the library itself uses, and not in the library.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

#include <lux/communication/transport/ShmRingReader.hpp>
#include <lux/communication/transport/ShmRingWriter.hpp>
#include <lux/communication/transport/TcpTransportReader.hpp>
#include <lux/communication/transport/TcpTransportWriter.hpp>

namespace test_transport
{
    namespace transport = lux::communication::transport;

    // ── Shared-memory rings ──

    /// Copy @p data into the next slot and commit it.  False when the ring
    /// is full (or @p size is more than a slot holds).
    inline bool ringWrite(transport::ShmRingWriter& writer, const void* data, uint32_t size)
    {
        if (size > writer.maxPayloadSize())
            return false;
        void* payload = writer.acquireSlot();
        if (!payload)
            return false;
        std::memcpy(payload, data, size);
        writer.commitSlot(size);
        return true;
    }

    /// Is the ring full?  (A slot acquired and not committed is simply given
    /// again by the next acquireSlot().)
    inline bool ringFull(transport::ShmRingWriter& writer)
    {
        return writer.acquireSlot() == nullptr;
    }

    /// Copy the next message into @p buffer and give its slot back.
    /// @return Bytes copied, or 0 when there is nothing.
    inline uint32_t ringRead(transport::ShmRingReader& reader, void* buffer, uint32_t max_size)
    {
        auto view = reader.acquireReadView();
        if (!view)
            return 0;
        const uint32_t size = std::min(view.size(), max_size);
        std::memcpy(buffer, view.data(), size);
        return size;
    }

    // ── TCP ──

    /// connectAsync(), then advance() until it is decided.  True when the
    /// publisher accepted this subscriber.
    inline bool tcpConnect(transport::TcpTransportReader& reader,
                           std::chrono::milliseconds timeout = transport::TcpTransportReader::kConnectTimeout)
    {
        using State = transport::TcpTransportReader::State;
        reader.connectAsync(timeout);
        while (reader.state() == State::Connecting || reader.state() == State::Greeting)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
            reader.advance();
        }
        return reader.isConnected();
    }

    /// Read what has arrived, without waiting.  True when at least one frame
    /// was delivered to @p cb.
    template <typename Callback>
    bool tcpPoll(transport::TcpTransportReader& reader, Callback&& cb)
    {
        bool delivered = false;
        reader.onDataReady([&](const transport::FrameHeader& hdr, const void* payload, uint32_t size)
        {
            delivered = true;
            cb(hdr, payload, size);
        });
        return delivered;
    }

    /// Wait for a connection, then poll() until its handshake is decided —
    /// at most @p wait in all.
    inline void tcpAccept(transport::TcpTransportWriter& writer, std::chrono::milliseconds wait)
    {
        using Clock = std::chrono::steady_clock;
        const auto until = Clock::now() + wait;
        const size_t before = writer.connectionCount() + writer.pendingCount();
        while (writer.connectionCount() + writer.pendingCount() == before && Clock::now() < until)
        {
            writer.onAcceptReady();
            if (writer.connectionCount() + writer.pendingCount() == before)
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        while (writer.pendingCount() > 0 && Clock::now() < until)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
            writer.poll();
        }
    }
} // namespace test_transport
