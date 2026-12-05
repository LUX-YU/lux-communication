#pragma once
/// Cross-process "the registry changed" notification.
///
/// Lets ShmRegistry::waitForChange() block in the kernel instead of polling
/// the generation counter.  Broadcast semantics: one notify wakes every
/// waiter, in every process, and a wake-up can never be lost.
///
///   POSIX:   platform::waitOnWord() (a futex on Linux) on ShmRegistryHeader::change_seq.
///   Windows: one-shot manual-reset named event per generation value
///            (see RegistryNotifyWin.cpp for why that is race-free).
#include <chrono>
#include <cstddef>
#include <cstdint>
#include "ShmRegistryDefs.hpp"

namespace lux::communication::discovery::detail
{
    /// Wake every thread blocked in registryWait() for @p old_generation.
    /// Call after the generation counter has been advanced past it.
    void registryNotify(ShmRegistryHeader *hdr, size_t domain_id,
                        uint64_t old_generation);

    /// Block until notified or @p timeout elapses, unless the generation has
    /// already moved past @p known_generation.  May return spuriously — the
    /// caller re-checks the generation.
    void registryWait(ShmRegistryHeader *hdr, size_t domain_id,
                      uint64_t known_generation,
                      std::chrono::milliseconds timeout);

} // namespace lux::communication::discovery::detail
