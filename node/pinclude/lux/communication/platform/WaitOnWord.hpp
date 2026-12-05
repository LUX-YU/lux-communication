#pragma once
/// Sleeping on a 32-bit word until another thread changes it — the one place
/// the library talks to the kernel's address-based wait (futex on Linux and
/// Android, WaitOnAddress on Windows).  Everything that blocks without a lock
/// is built on it: detail::EventCount within a process, the registry's
/// change notification across processes (Linux).  (The IO thread's wake
/// channel is not: it has to be something a reactor can wait on — ShmWake.hpp.)

#include <atomic>
#include <chrono>
#include <cstdint>

namespace lux::communication::platform
{
    /// Who sleeps on the word.
    enum class WordScope
    {
        Process, ///< threads of this process only
        Machine, ///< the word is in shared memory, the sleeper may be in another process
    };

    /// Whether WordScope::Machine works here.  Windows has no address wait
    /// across processes: there the callers use named events instead.
    constexpr bool kHasMachineWideWordWait =
#ifdef _WIN32
        false;
#else
        true;
#endif

    /// No timeout.
    inline constexpr std::chrono::microseconds kWaitForever = std::chrono::microseconds::max();

    /// Sleep while @p word holds @p expected, until woken or @p timeout has
    /// passed.  Returns at once when the word holds something else already,
    /// so a wake that came between reading the word and calling this is not
    /// slept through.  May also return for no reason: the caller looks again.
    void waitOnWord(std::atomic<uint32_t> &word, uint32_t expected, std::chrono::microseconds timeout,
                    WordScope scope);

    /// Wake every sleeper on @p word.  The caller has changed the word first.
    void wakeAllOnWord(std::atomic<uint32_t> &word, WordScope scope);

} // namespace lux::communication::platform
