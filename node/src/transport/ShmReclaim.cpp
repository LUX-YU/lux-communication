#include <lux/communication/transport/ShmReclaim.hpp>

#include <lux/communication/platform/Process.hpp>
#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/transport/ShmNames.hpp>

namespace lux::communication::transport
{
    size_t reclaimOrphanedSegments()
    {
        size_t removed = 0;
        for (const auto &name : platform::listSharedMemory(kShmNamePrefix))
        {
            const auto owner = shmOwner(name);
            if (!owner)
                continue; // not one to judge: the registry, which belongs to no single process
            if (owner->pid_namespace != platform::pidNamespace())
                continue; // made in another PID namespace: its process cannot be seen from here
            if (platform::processAlive(owner->process))
                continue; // still in use
            platform::SharedMemorySegment::remove(name);
            ++removed;
        }
        return removed;
    }

} // namespace lux::communication::transport
