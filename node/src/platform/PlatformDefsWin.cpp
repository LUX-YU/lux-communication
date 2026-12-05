#include "lux/communication/platform/Process.hpp"

#include <mutex>
#include <optional>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

namespace lux::communication::platform
{
    namespace
    {
        /// When process @p pid started (its creation time, in FILETIME units).
        /// nullopt when there is no such process, or it has ended; 0 when it
        /// exists but is not ours to look at.
        std::optional<uint64_t> startOf(uint32_t pid)
        {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
            if (!h)
            {
                // No such process is ERROR_INVALID_PARAMETER.  Anything else
                // (typically access denied) means it exists but is not ours to open.
                return GetLastError() == ERROR_INVALID_PARAMETER ? std::nullopt : std::optional<uint64_t>(0);
            }
            std::optional<uint64_t> start;
            // A process object outlives the process while handles to it are open.
            if (WaitForSingleObject(h, 0) == WAIT_TIMEOUT)
            {
                FILETIME created, exited, kernel, user;
                start = GetProcessTimes(h, &created, &exited, &kernel, &user)
                            ? (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime
                            : 0;
            }
            CloseHandle(h);
            return start;
        }
    }

    uint32_t currentPid()
    {
        return static_cast<uint32_t>(GetCurrentProcessId());
    }

    ProcessId currentProcess()
    {
        static const ProcessId self{currentPid(), startOf(currentPid()).value_or(0)};
        return self;
    }

    // Named objects are kept apart by session (Local\), and are gone with
    // their last handle: nothing here needs telling apart.
    uint64_t pidNamespace() { return 0; }

    const std::string &currentHostname()
    {
        static const std::string name = []
        {
            char buf[256]{};
            DWORD size = sizeof(buf);
            if (GetComputerNameExA(ComputerNameDnsHostname, buf, &size))
                return std::string(buf, size);
            return std::string("unknown");
        }();
        return name;
    }

    uint64_t steadyNowNs()
    {
        static const LARGE_INTEGER freq = []
        {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            return f;
        }();

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);

        // Whole seconds and the remainder separately: ticks * 1e9 in one go
        // overflows 64 bits after about half an hour of uptime at 10 MHz.
        const uint64_t ticks = static_cast<uint64_t>(now.QuadPart);
        const uint64_t hz = static_cast<uint64_t>(freq.QuadPart);
        return (ticks / hz) * 1000000000ULL + (ticks % hz) * 1000000000ULL / hz;
    }

    bool processAlive(uint32_t pid)
    {
        return startOf(pid).has_value();
    }

    bool processAlive(const ProcessId &process)
    {
        const auto start = startOf(process.pid);
        if (!start)
            return false;
        // A start we cannot read, or did not know: the PID is all there is to go by.
        return *start == 0 || process.start == 0 || *start == process.start;
    }

} // namespace lux::communication::platform
