#include "lux/communication/platform/SharedMemory.hpp"

// Android: bionic has no POSIX named shared memory (shm_open / shm_unlink), so
// there is none here — platform::kHasNamedSharedMemory is false, nobody asks
// for a segment, and open() gives nullptr to whoever does.  Processes of one
// device find each other over the network instead (see node/README.md).
//
// (An Android backend would use ASharedMemory_create, API 26+: an anonymous
// fd that has to be handed to the peer over binder or a Unix socket rather
// than opened by name — another way of setting a channel up, not another
// implementation of this file.)

namespace lux::communication::platform
{
    struct SharedMemorySegment::Impl
    {
        std::string nm;
    };

    SharedMemorySegment *SharedMemorySegment::openNamed(
        const std::string &, size_t, bool, HugePageOption)
    {
        return nullptr;
    }

    SharedMemorySegment *SharedMemorySegment::openExistingNamed(const std::string &)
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


    bool SharedMemorySegment::wasCreated() const { return false; }
    void SharedMemorySegment::unlink() {}

    void SharedMemorySegment::removeNamed(const std::string &) {}

    bool SharedMemorySegment::roomFor(size_t) { return true; } // creating fails by itself here

    std::vector<std::string> listSharedMemory(const std::string &)
    {
        return {}; // nothing outlives its users here
    }

} // namespace lux::communication::platform
