#pragma once
/// Processes of this machine, and the names of shared memory: the library's
/// own (the public PlatformDefs.hpp has only the clock its templates use).
#include <cstdint>
#include <string>

#include <lux/communication/platform/PlatformDefs.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::platform
{
    /// Convert a logical name like "lux_discovery_0" to a platform-specific SHM name.
    /// POSIX:   "/lux_discovery_0"
    /// Windows: "Local\lux_discovery_0"
    inline std::string shmPlatformName(const std::string &logical_name)
    {
#ifdef _WIN32
        return "Local\\" + logical_name;
#else
        return "/" + logical_name;
#endif
    }

    /// Get the current process ID.
    LUX_COMMUNICATION_PUBLIC uint32_t currentPid();

    /// A process on this machine, told apart from one that later gets the
    /// same number: its ID and when it started.
    struct ProcessId
    {
        uint32_t pid   = 0;
        uint64_t start = 0; ///< when it started, in the system's own units; 0 = not known

        bool operator==(const ProcessId &) const = default;
        auto operator<=>(const ProcessId &) const = default;
    };

    /// This process.
    LUX_COMMUNICATION_PUBLIC ProcessId currentProcess();

    /// The PID namespace this process is in: what its process IDs are numbers
    /// in.  Processes of different namespaces (containers) cannot see each
    /// other, and may have the same ID.  Linux: the namespace's inode
    /// (/proc/self/ns/pid); 0 where there is no such thing, or it cannot be
    /// read.  Looked up once.
    LUX_COMMUNICATION_PUBLIC uint64_t pidNamespace();

    /// The hostname of this machine, for messages.  Machines are not told
    /// apart by it (see discovery::MachineId): Android devices all call
    /// themselves "localhost".  Looked up once.
    LUX_COMMUNICATION_PUBLIC const std::string &currentHostname();

    /// Whether a process with this ID exists on this machine right now.
    /// PIDs are recycled, so "true" does not prove it is the same program
    /// that had the ID earlier; "false" does prove that one is gone.
    LUX_COMMUNICATION_PUBLIC bool processAlive(uint32_t pid);

    /// Whether @p process is still running: false once it has ended, also
    /// when its ID has been given to another process since.  A process that
    /// may not be looked at (another user's) counts as running.
    LUX_COMMUNICATION_PUBLIC bool processAlive(const ProcessId &process);
} // namespace lux::communication::platform
