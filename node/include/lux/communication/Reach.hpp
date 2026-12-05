#pragma once
#include <cstdint>

namespace lux::communication
{
    /// How far communication may reach.  Each level includes the previous one.
    ///
    /// Set on a Node (the default for everything it creates) and optionally
    /// tightened per Publisher / Subscriber; the effective reach of an endpoint
    /// is the smaller of the two.
    enum class Reach : uint8_t
    {
        /// Same process only (shared_ptr zero-copy).  No discovery, no IO thread
        /// work, nothing visible outside the process.
        Process = 0,

        /// + other processes on this machine (shared memory).  Peers are found
        /// through the SHM registry; no sockets are opened.
        Machine = 1,

        /// + other machines (UDP / TCP).  Adds LAN multicast discovery, which
        /// binds network sockets — desktop firewalls may ask for permission.
        Network = 2,
    };
} // namespace lux::communication
