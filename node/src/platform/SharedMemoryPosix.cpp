#include "lux/communication/platform/SharedMemory.hpp"
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

namespace lux::communication::platform
{
    namespace
    {
        /// Whether the object behind @p fd is at least @p size bytes — waiting
        /// a little for it to become so.
        ///
        /// Creating a segment takes two steps here, shm_open() and
        /// ftruncate(), and between them the name exists with nothing behind
        /// it.  Mapping it then succeeds, and the first access is a SIGBUS;
        /// the same goes for a segment left behind smaller than the caller
        /// expects.  So an existing segment is only mapped once it is seen to
        /// be large enough.
        bool largeEnough(int fd, size_t size)
        {
            constexpr int kTries = 500; // about half a second: creators take microseconds
            for (int i = 0; i < kTries; ++i)
            {
                struct stat st{};
                if (fstat(fd, &st) != 0)
                    return false;
                if (static_cast<size_t>(st.st_size) >= size)
                    return true;
                const struct timespec pause{0, 1'000'000};
                nanosleep(&pause, nullptr);
            }
            return false;
        }
    }

    struct SharedMemorySegment::Impl
    {
        int fd = -1;
        void *mapped = nullptr;
        size_t sz = 0;
        std::string nm;
        bool created = false;
    };

    SharedMemorySegment *SharedMemorySegment::openNamed(
        const std::string &name, size_t size, bool create, HugePageOption huge)
    {
        int fd = -1;
        bool created = false;

        if (create)
        {
            // Exclusive create — tells us whether we are the first process.
            fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0666);
            if (fd >= 0)
            {
                created = true;
                if (ftruncate(fd, static_cast<off_t>(size)) != 0)
                {
                    ::close(fd);
                    shm_unlink(name.c_str());
                    return nullptr;
                }
            }
            else if (errno == EEXIST)
            {
                fd = shm_open(name.c_str(), O_RDWR, 0666);
            }
        }
        else
        {
            fd = shm_open(name.c_str(), O_RDWR, 0666);
        }

        if (fd < 0)
            return nullptr;

        if (!created && !largeEnough(fd, size))
        {
            ::close(fd);
            return nullptr;
        }

        // ── Try huge-page mmap if requested ──
        if (huge == HugePageOption::TryHuge)
        {
#ifdef MAP_HUGETLB
            constexpr size_t kHugePageSize = 2 * 1024 * 1024;
            size_t aligned_size = (size + kHugePageSize - 1) & ~(kHugePageSize - 1);

            // ftruncate to aligned size for huge pages.
            if (created)
            {
                if (ftruncate(fd, static_cast<off_t>(aligned_size)) != 0)
                {
                    // fallback — keep original size
                    aligned_size = size;
                }
            }

            void *mapped = mmap(nullptr, aligned_size, PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_HUGETLB, fd, 0);
            if (mapped != MAP_FAILED)
            {
                // A new segment reads as zeros already (see below).
                auto *seg = new SharedMemorySegment();
                seg->impl_ = new Impl{fd, mapped, aligned_size, name, created};
                return seg;
            }
            // Fall through to normal mmap.
#endif
        }

        // ── Normal mmap path ──
        void *mapped = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED)
        {
            ::close(fd);
            return nullptr;
        }

        // A segment we just created reads as zeros: ftruncate() extended a new
        // object, and the system hands out zeroed pages as they are first
        // touched.  Writing the zeros again would only make every page of it
        // resident at once — a whole ring or data pool, tens of megabytes,
        // most of which a small message never reaches.

        auto *seg = new SharedMemorySegment();
        seg->impl_ = new Impl{fd, mapped, size, name, created};
        return seg;
    }

    SharedMemorySegment *SharedMemorySegment::openExistingNamed(const std::string &name)
    {
        const int fd = shm_open(name.c_str(), O_RDWR, 0666);
        if (fd < 0)
            return nullptr;

        // Its size is the one its creator gave it — once it has: see
        // largeEnough().  The creator sets it in one step, so a size that is
        // there is the whole size.
        struct stat st{};
        if (!largeEnough(fd, 1) || fstat(fd, &st) != 0 || st.st_size <= 0)
        {
            ::close(fd);
            return nullptr;
        }
        const size_t size = static_cast<size_t>(st.st_size);

        void *mapped = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED)
        {
            ::close(fd);
            return nullptr;
        }

        auto *seg = new SharedMemorySegment();
        seg->impl_ = new Impl{fd, mapped, size, name, false};
        return seg;
    }

    SharedMemorySegment::~SharedMemorySegment()
    {
        if (impl_)
        {
            if (impl_->mapped && impl_->mapped != MAP_FAILED)
            {
                munmap(impl_->mapped, impl_->sz);
            }
            if (impl_->fd >= 0)
            {
                ::close(impl_->fd);
            }
            delete impl_;
        }
    }

    void *SharedMemorySegment::data() { return impl_ ? impl_->mapped : nullptr; }
    const void *SharedMemorySegment::data() const { return impl_ ? impl_->mapped : nullptr; }
    size_t SharedMemorySegment::size() const { return impl_ ? impl_->sz : 0; }


    bool SharedMemorySegment::wasCreated() const { return impl_ && impl_->created; }

    void SharedMemorySegment::unlink()
    {
        if (!impl_)
            return;
        // Only while the name is still ours: an object made again under it
        // since (a publisher that lost a subscriber and found it again) is
        // somebody else's, and must stay findable.
        struct stat mine{};
        struct stat named{};
        const int other = shm_open(impl_->nm.c_str(), O_RDONLY, 0);
        if (other < 0)
            return; // gone already
        const bool same = fstat(impl_->fd, &mine) == 0 && fstat(other, &named) == 0 &&
                          mine.st_dev == named.st_dev && mine.st_ino == named.st_ino;
        ::close(other);
        if (same)
            shm_unlink(impl_->nm.c_str());
    }

    void SharedMemorySegment::removeNamed(const std::string &name)
    {
        shm_unlink(name.c_str());
    }

    bool SharedMemorySegment::roomFor(size_t bytes)
    {
        // Where shm_open() keeps its objects (glibc, musl).  Not there, or
        // not asked: no answer, so no objection.
        struct statvfs fs{};
        if (statvfs("/dev/shm", &fs) != 0)
            return true;
        return static_cast<unsigned long long>(fs.f_bavail) * fs.f_frsize >= bytes;
    }

    std::vector<std::string> listSharedMemory(const std::string &prefix)
    {
        std::vector<std::string> names;

        // Where glibc and musl keep what shm_open() creates.  POSIX has no
        // call for listing them; a system that keeps them elsewhere simply
        // shows none here.
        DIR *dir = opendir("/dev/shm");
        if (!dir)
            return names;
        while (const dirent *entry = readdir(dir))
        {
            const std::string name = entry->d_name;
            if (name.compare(0, prefix.size(), prefix) == 0)
                names.push_back(name);
        }
        closedir(dir);
        return names;
    }

} // namespace lux::communication::platform
