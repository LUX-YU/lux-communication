#include "lux/communication/platform/SharedMemory.hpp"

// Android stub: bionic has no POSIX named shared memory (shm_open/shm_unlink),
// so the SHM transport is unavailable — open() always returns nullptr and the
// callers (ShmRegistry / ShmDataPool) fall back to their non-SHM paths, which
// is the same contract they already honour when shm_open fails on Linux.
//
// A real Android backend would use ASharedMemory_create (API 26+); that yields
// an anonymous fd which must be passed to peers over binder or a Unix socket
// rather than attached by name, so it is a transport-negotiation change, not a
// drop-in replacement. Tracked as future work.

namespace lux::communication::platform
{
    struct SharedMemorySegment::Impl
    {
        std::string nm;
    };

    SharedMemorySegment *SharedMemorySegment::open(
        const std::string &, size_t, bool, HugePageOption)
    {
        return nullptr;
    }

    SharedMemorySegment::~SharedMemorySegment()
    {
        delete impl_;
        impl_ = nullptr;
    }

    void *SharedMemorySegment::data() { return nullptr; }
    const void *SharedMemorySegment::data() const { return nullptr; }
    size_t SharedMemorySegment::size() const { return 0; }

    const std::string &SharedMemorySegment::name() const
    {
        static const std::string kEmpty;
        return impl_ ? impl_->nm : kEmpty;
    }

    bool SharedMemorySegment::wasCreated() const { return false; }
    bool SharedMemorySegment::isHugePage() const { return false; }
    void SharedMemorySegment::unlink() {}
} // namespace lux::communication::platform
