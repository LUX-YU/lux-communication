#include "lux/communication/platform/Process.hpp"
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <climits>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <signal.h>
#include <sys/stat.h>

namespace lux::communication::platform
{
    namespace
    {
        /// When process @p pid started: field 22 of /proc/<pid>/stat, in clock
        /// ticks since boot.  nullopt when there is no such process; 0 when it
        /// exists but its start cannot be read (hidden from us, or no /proc).
        std::optional<uint64_t> startOf(uint32_t pid)
        {
            char path[48];
            std::snprintf(path, sizeof(path), "/proc/%u/stat", pid);
            const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                return processAlive(pid) ? std::optional<uint64_t>(0) : std::nullopt;

            char buf[1024];
            const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
            ::close(fd);
            if (n <= 0)
                return 0;
            buf[n] = '\0';

            // Field 2, the command name, is in parentheses and may contain
            // anything: count the fields from the last ')'.
            const char *q = std::strrchr(buf, ')');
            if (!q)
                return 0;
            int field = 2;
            for (++q; *q && field < 22; ++q)
                if (*q == ' ')
                    ++field;
            return field == 22 ? std::strtoull(q, nullptr, 10) : 0;
        }
    }

    uint32_t currentPid()
    {
        return static_cast<uint32_t>(getpid());
    }

    ProcessId currentProcess()
    {
        // Looked up once — again in a child after fork(), which has a PID of its own.
        static std::mutex mutex;
        static ProcessId self;
        const uint32_t pid = currentPid();
        std::lock_guard lock(mutex);
        if (self.pid != pid)
            self = ProcessId{pid, startOf(pid).value_or(0)};
        return self;
    }

    uint64_t pidNamespace()
    {
        static const uint64_t ns = []() -> uint64_t
        {
            struct stat st{};
            return ::stat("/proc/self/ns/pid", &st) == 0 ? static_cast<uint64_t>(st.st_ino) : 0;
        }();
        return ns;
    }

    const std::string &currentHostname()
    {
        static const std::string name = []
        {
            char buf[_POSIX_HOST_NAME_MAX + 1]{};
            if (gethostname(buf, sizeof(buf)) == 0)
            {
                buf[sizeof(buf) - 1] = '\0';
                return std::string(buf);
            }
            return std::string("unknown");
        }();
        return name;
    }

    uint64_t steadyNowNs()
    {
        struct timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
    }

    bool processAlive(uint32_t pid)
    {
        // Signal 0 delivers nothing; it only checks that the target exists.
        // EPERM means it exists but belongs to someone else.
        return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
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
