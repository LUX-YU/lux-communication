#pragma once
/// What a process that died left behind.
///
/// A publisher's rings and data pool, and a node's wake page, are named
/// shared-memory objects.  Their creator removes the names when it is done —
/// unless it crashes first.  Windows then frees the objects with the last
/// handle; on Linux they stay in /dev/shm, pools and all, until the machine
/// restarts.  Every such name says who created it (ShmNames.hpp: process ID,
/// when the process started, its PID namespace), so whoever comes later can
/// tell that nobody is left to use them.
#include <cstddef>

#include <lux/communication/visibility.h>

namespace lux::communication::transport
{
    /// Remove the rings, pools and wake pages on this machine whose creating
    /// process no longer exists.  Returns how many names were removed.
    ///
    /// Safe at any time: a process still mapping such an object keeps its
    /// mapping, and has nobody left to talk to through it anyway.  A process
    /// whose ID has been given to a new one counts as gone (its start time
    /// says so).  What a process of another PID namespace made — a container
    /// sharing /dev/shm — is never touched: whether that process lives
    /// cannot be seen from here.
    LUX_COMMUNICATION_PUBLIC size_t reclaimOrphanedSegments();

} // namespace lux::communication::transport
