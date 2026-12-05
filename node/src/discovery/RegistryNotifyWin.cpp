/// RegistryNotify — Windows implementation using one-shot named events.
///
/// Windows has no cross-process futex (WaitOnAddress is per-process), and a
/// single shared event cannot broadcast safely: an auto-reset event wakes one
/// waiter, and resetting a manual-reset event races with late waiters.
///
/// Instead, every generation value gets its own manual-reset event that is
/// set exactly once — when the generation moves past it — and never reset:
///
///   waiter (known = g):  h = CreateEvent("…_gen_g")      // unsignalled if new
///                        if (generation == g) Wait(h)
///   writer (g → g+1):    generation = g+1                 // done by the caller
///                        h = OpenEvent("…_gen_g");  if (h) SetEvent(h)
///
/// The waiter creates the event *before* re-checking the generation, and the
/// writer advances the generation *before* opening the event, so either the
/// waiter sees the new generation or the writer finds (and sets) the event —
/// no interleaving loses the wake-up.  The kernel object lives exactly as long
/// as somebody waits on it; with no waiters, notify is one failed OpenEvent.
#include "lux/communication/discovery/RegistryNotify.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <string>

namespace lux::communication::discovery::detail
{
    static std::string eventName(size_t domain_id, uint64_t generation)
    {
        return "Local\\lux_discovery_" + std::to_string(domain_id) +
               "_gen_" + std::to_string(generation);
    }

    void registryNotify(ShmRegistryHeader * /*hdr*/, size_t domain_id,
                        uint64_t old_generation)
    {
        const std::string name = eventName(domain_id, old_generation);
        HANDLE h = OpenEventA(EVENT_MODIFY_STATE, FALSE, name.c_str());
        if (!h)
            return; // nobody is waiting on this generation
        SetEvent(h);
        CloseHandle(h);
    }

    void registryWait(ShmRegistryHeader *hdr, size_t domain_id,
                      uint64_t known_generation,
                      std::chrono::milliseconds timeout)
    {
        const DWORD ms = timeout.count() > 0 ? static_cast<DWORD>(timeout.count()) : 0;

        const std::string name = eventName(domain_id, known_generation);
        HANDLE h = CreateEventA(nullptr, /*bManualReset=*/TRUE,
                                /*bInitialState=*/FALSE, name.c_str());
        if (!h)
        {
            Sleep(ms < 1 ? ms : 1); // degrade to polling rather than spin
            return;
        }

        // Re-check only after the event exists (see the file comment).
        if (hdr->generation.load(std::memory_order_acquire) == known_generation)
            WaitForSingleObject(h, ms);

        CloseHandle(h);
    }

} // namespace lux::communication::discovery::detail
