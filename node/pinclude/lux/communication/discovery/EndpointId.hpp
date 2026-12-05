#pragma once
/// Who an endpoint is, and where it lives: the identity every part of the
/// library compares endpoints by.
#include <compare>
#include <cstddef>
#include <cstdint>

#include <lux/communication/platform/Process.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::discovery
{
    /// The processes that reach each other through shared memory: those whose
    /// discovery services opened the same machine-wide registry.  Whoever
    /// creates the registry draws the value at random, and everybody who
    /// opens it reads it from there; a process without a registry (Android)
    /// draws its own, and is a machine of its own.
    ///
    /// Not the hostname: Android devices all call themselves "localhost", two
    /// Windows sessions or two containers with their own /dev/shm share a
    /// hostname but no registry, and two machines may have been given the
    /// same name.
    struct MachineId
    {
        uint64_t value = 0; ///< never 0 once drawn

        bool operator==(const MachineId &) const = default;
        auto operator<=>(const MachineId &) const = default;

        /// A new one.
        LUX_COMMUNICATION_PUBLIC static MachineId draw();
    };

    /// One publisher or subscriber, wherever it is.
    struct EndpointId
    {
        MachineId           machine;
        platform::ProcessId process;
        /// Tells apart the endpoints of one process (in one domain); never 0.
        uint32_t            index = 0;

        bool operator==(const EndpointId &) const = default;
        auto operator<=>(const EndpointId &) const = default;

        /// In the same process as @p other.
        bool sameProcess(const EndpointId &other) const
        {
            return machine == other.machine && process == other.process;
        }

        /// The whole identity in 64 bits, for where there is no room for
        /// more: FrameHeader::publisher, the TCP handshake.
        uint64_t tag() const
        {
            auto mix = [](uint64_t h, uint64_t v)
            {
                h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
                h ^= h >> 31;
                return h * 0xBF58476D1CE4E5B9ull;
            };
            uint64_t h = mix(machine.value, process.start);
            h = mix(h, (static_cast<uint64_t>(process.pid) << 32) | index);
            return h;
        }
    };

    /// Where a channel from a publisher ends: one node of one process.  The
    /// subscribers of that node that take the same encoding over the same
    /// transport share the channel — one ring, one TCP connection, one copy
    /// of each datagram.
    struct ReceiverId
    {
        MachineId           machine;
        platform::ProcessId process;
        uint32_t            node = 0; ///< Node::index(); never 0

        bool operator==(const ReceiverId &) const = default;

        /// The receiver @p subscriber belongs to, @p node being its node.
        static ReceiverId of(const EndpointId &subscriber, uint32_t node)
        {
            return ReceiverId{subscriber.machine, subscriber.process, node};
        }

        /// The whole identity in 64 bits: the TCP handshake names it.
        uint64_t tag() const
        {
            // Not EndpointId::tag() of anything: the top bit of the index
            // part keeps the two apart.
            return EndpointId{machine, process, node | 0x8000'0000u}.tag();
        }
    };

} // namespace lux::communication::discovery
