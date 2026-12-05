/// RegistryNotify on POSIX: platform::waitOnWord() on a word in shared memory.
///
/// ShmRegistryHeader::change_seq is a 32-bit word that is bumped on every
/// notify.  A waiter samples it, re-checks the generation, then waits while
/// the word still holds the sample: if a notify slipped in between, the word
/// no longer matches and the wait returns at once, so a wake-up cannot be
/// lost.  A notify wakes every waiter in every process.
///
// The word is in shared memory: WordScope::Machine.
#include "lux/communication/discovery/RegistryNotify.hpp"

#include "lux/communication/platform/WaitOnWord.hpp"

namespace lux::communication::discovery::detail
{
    void registryNotify(ShmRegistryHeader *hdr, size_t /*domain_id*/,
                        uint64_t /*old_generation*/)
    {
        hdr->change_seq.fetch_add(1, std::memory_order_release);
        platform::wakeAllOnWord(hdr->change_seq, platform::WordScope::Machine);
    }

    void registryWait(ShmRegistryHeader *hdr, size_t /*domain_id*/,
                      uint64_t known_generation,
                      std::chrono::milliseconds timeout)
    {
        // Sample the futex word first, then re-check the generation.
        const uint32_t seen = hdr->change_seq.load(std::memory_order_acquire);
        if (hdr->generation.load(std::memory_order_acquire) != known_generation)
            return;

        // Returns on wake, timeout, word changed, or a signal — the caller
        // re-checks the generation in every case.
        platform::waitOnWord(hdr->change_seq, seen, timeout, platform::WordScope::Machine);
    }

} // namespace lux::communication::discovery::detail
