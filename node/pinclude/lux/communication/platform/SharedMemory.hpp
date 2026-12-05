#pragma once
#include <cstddef>
#include <memory>
#include <string>
#include <vector>
#include <lux/communication/platform/Process.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::platform
{
    /// Huge page selection.
    enum class HugePageOption
    {
        None,      ///< Standard pages (4KB)
        TryHuge,   ///< Try huge pages, fallback to standard if unavailable
    };

    /// RAII wrapper for a named shared memory segment.
    /// Provides cross-platform create/open/map functionality.
    ///   Linux:   shm_open + mmap
    ///   Windows: CreateFileMapping + MapViewOfFile
    class LUX_COMMUNICATION_PUBLIC SharedMemorySegment
    {
    public:
        /// Create or open a named shared memory segment.
        /// @param name    Its logical name ("lux_ring_..."); the platform's form
        ///                of it (shmPlatformName()) is made here.
        /// @param size    Byte size of the segment
        /// @param create  If true, create the segment (or open if it already exists).
        ///                If false, only open an existing segment (null on failure).
        /// @param huge    Huge pages option (default: None — standard pages).
        /// @return The segment, or null on failure.
        static std::unique_ptr<SharedMemorySegment> open(const std::string &name, size_t size, bool create,
                                                         HugePageOption huge = HugePageOption::None)
        {
            return std::unique_ptr<SharedMemorySegment>(openNamed(shmPlatformName(name), size, create, huge));
        }

        /// Open a segment that exists and map all of it, however large its
        /// creator made it (size() then says how large; where the system
        /// only knows that in whole pages, rounded up to one).
        ///
        /// For a reader that learns the size from the segment's own header:
        /// mapping a part first and the whole afterwards would be two opens,
        /// and the segment can be removed between them.
        /// @return The segment, or null when there is none of that (logical) name.
        static std::unique_ptr<SharedMemorySegment> openExisting(const std::string &name)
        {
            return std::unique_ptr<SharedMemorySegment>(openExistingNamed(shmPlatformName(name)));
        }

        ~SharedMemorySegment();

        SharedMemorySegment(const SharedMemorySegment &) = delete;
        SharedMemorySegment &operator=(const SharedMemorySegment &) = delete;

        /// Mapped memory address.
        void *data();
        const void *data() const;

        /// Size of the mapped region.
        size_t size() const;

        /// True if this call was the one that created the segment (vs opened existing).
        bool wasCreated() const;

        /// Remove the underlying OS shared memory object's name — while it is
        /// still this object's: one made again under the name since is left
        /// alone.  On Linux: shm_unlink.  On Windows: no-op (auto-cleaned when
        /// all handles close).
        void unlink();

        /// The same for a segment this process does not have open: remove
        /// the one of logical name @p name.  Whoever has it mapped keeps the
        /// mapping; nobody else finds it any more.
        static void remove(const std::string &name) { removeNamed(shmPlatformName(name)); }

        /// Whether a segment of @p bytes fits in the shared memory left.  On
        /// Linux an object can be made as large as asked, and touching more
        /// than /dev/shm holds then kills the process (SIGBUS) — so creators
        /// ask first.  Elsewhere creating it fails by itself: always true.
        static bool roomFor(size_t bytes);

    private:
        SharedMemorySegment() = default;

        // The platform's part, on the platform's form of the name.
        static SharedMemorySegment *openNamed(const std::string &name, size_t size, bool create, HugePageOption huge);
        static SharedMemorySegment *openExistingNamed(const std::string &name);
        static void removeNamed(const std::string &name);
        struct Impl;
        Impl *impl_ = nullptr;
    };

    /// The logical names (what shmPlatformName() takes) of the shared memory
    /// objects on this machine that start with @p prefix.
    ///
    /// Only where such objects outlive their users and can be listed, which
    /// is Linux (/dev/shm).  Empty elsewhere: Windows frees an object with
    /// its last handle, so there is never anything left over to look for.
    LUX_COMMUNICATION_PUBLIC std::vector<std::string> listSharedMemory(const std::string &prefix);

    /// Whether this platform has named shared memory at all.  Android's
    /// bionic has no shm_open: every open() there fails by design, not by
    /// accident, so what is built on it is left out instead of retried.
#ifdef __ANDROID__
    inline constexpr bool kHasNamedSharedMemory = false;
#else
    inline constexpr bool kHasNamedSharedMemory = true;
#endif

} // namespace lux::communication::platform
