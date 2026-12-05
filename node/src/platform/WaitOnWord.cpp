#include "lux/communication/platform/WaitOnWord.hpp"

#include <climits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <synchapi.h>
#pragma comment(lib, "Synchronization.lib")
#else
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace lux::communication::platform
{
    static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t) && std::atomic<uint32_t>::is_always_lock_free,
                  "the kernel waits on the word itself");

#ifdef _WIN32

    void waitOnWord(std::atomic<uint32_t> &word, uint32_t expected, std::chrono::microseconds timeout, WordScope)
    {
        // Milliseconds are all the API has: round up, so as not to spin.
        DWORD ms = INFINITE;
        if (timeout != kWaitForever)
        {
            const long long rounded = (timeout.count() + 999) / 1000;
            ms = rounded >= static_cast<long long>(INFINITE) ? INFINITE - 1 : static_cast<DWORD>(rounded);
        }
        WaitOnAddress(reinterpret_cast<volatile void *>(&word), &expected, sizeof(expected), ms);
    }

    void wakeAllOnWord(std::atomic<uint32_t> &word, WordScope)
    {
        WakeByAddressAll(reinterpret_cast<void *>(&word));
    }

#else

    namespace
    {
        int futexOp(int op, WordScope scope)
        {
            // Without FUTEX_PRIVATE_FLAG the kernel finds the word by its
            // physical page: what a word in shared memory needs.
            return scope == WordScope::Process ? (op | FUTEX_PRIVATE_FLAG) : op;
        }
    }

    void waitOnWord(std::atomic<uint32_t> &word, uint32_t expected, std::chrono::microseconds timeout, WordScope scope)
    {
        struct timespec ts{};
        struct timespec *limit = nullptr;
        if (timeout != kWaitForever)
        {
            ts.tv_sec = static_cast<time_t>(timeout.count() / 1'000'000);
            ts.tv_nsec = static_cast<long>((timeout.count() % 1'000'000) * 1'000);
            limit = &ts;
        }
        // Returns on a wake, at the timeout, at once when the word is not
        // `expected` (EAGAIN), or on a signal (EINTR): the caller looks again.
        syscall(SYS_futex, reinterpret_cast<uint32_t *>(&word), futexOp(FUTEX_WAIT, scope), expected, limit,
                nullptr, 0);
    }

    void wakeAllOnWord(std::atomic<uint32_t> &word, WordScope scope)
    {
        syscall(SYS_futex, reinterpret_cast<uint32_t *>(&word), futexOp(FUTEX_WAKE, scope), INT_MAX, nullptr,
                nullptr, 0);
    }

#endif

} // namespace lux::communication::platform
