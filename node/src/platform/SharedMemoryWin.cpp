#include "lux/communication/platform/SharedMemory.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

namespace lux::communication::platform
{
    struct SharedMemorySegment::Impl
    {
        HANDLE hMap = NULL;
        void *mapped = nullptr;
        size_t sz = 0;
        std::string nm;
        bool created = false;
    };

    /// Try to enable SeLockMemoryPrivilege (required for SEC_LARGE_PAGES).
    static bool enableLockMemoryPrivilege()
    {
        HANDLE hToken = NULL;
        if (!OpenProcessToken(GetCurrentProcess(),
                              TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken))
            return false;

        TOKEN_PRIVILEGES tp;
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (!LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege",
                                   &tp.Privileges[0].Luid))
        {
            CloseHandle(hToken);
            return false;
        }

        BOOL ok = AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), NULL, NULL);
        DWORD err = GetLastError();
        CloseHandle(hToken);
        return ok && err == ERROR_SUCCESS;
    }

    SharedMemorySegment *SharedMemorySegment::openNamed(
        const std::string &name, size_t size, bool create, HugePageOption huge)
    {
        HANDLE hMap = NULL;
        bool created = false;

        if (create)
        {
            // ── Try huge-page path first ──
            if (huge == HugePageOption::TryHuge)
            {
                if (enableLockMemoryPrivilege())
                {
                    SIZE_T large_min = GetLargePageMinimum();
                    if (large_min > 0)
                    {
                        SIZE_T aligned = (size + large_min - 1) & ~(large_min - 1);
                        DWORD sizeHigh = static_cast<DWORD>(aligned >> 32);
                        DWORD sizeLow = static_cast<DWORD>(aligned & 0xFFFFFFFF);
                        hMap = CreateFileMappingA(
                            INVALID_HANDLE_VALUE, NULL,
                            PAGE_READWRITE | SEC_COMMIT | SEC_LARGE_PAGES,
                            sizeHigh, sizeLow, name.c_str());
                        if (hMap)
                        {
                            // It may be someone else's, of the same name.
                            const bool is_new = GetLastError() != ERROR_ALREADY_EXISTS;
                            void *mapped = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, aligned);
                            if (mapped)
                            {
                                // A new mapping backed by the paging file reads as zeros.
                                auto *seg = new SharedMemorySegment();
                                seg->impl_ = new Impl{hMap, mapped, aligned, name, is_new};
                                return seg;
                            }
                            CloseHandle(hMap);
                            hMap = NULL;
                        }
                    }
                }
                // Fall through to normal path.
            }

            // ── Normal path ──
            DWORD sizeHigh = static_cast<DWORD>(size >> 32);
            DWORD sizeLow = static_cast<DWORD>(size & 0xFFFFFFFF);
            hMap = CreateFileMappingA(
                INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                sizeHigh, sizeLow, name.c_str());
            if (hMap && GetLastError() != ERROR_ALREADY_EXISTS)
            {
                created = true;
            }
        }
        else
        {
            hMap = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        }

        if (!hMap)
            return nullptr;

        void *mapped = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, size);
        if (!mapped)
        {
            CloseHandle(hMap);
            return nullptr;
        }

        // A new mapping backed by the paging file reads as zeros, and its
        // pages are given out as they are first touched.  Writing the zeros
        // again would only make all of it resident at once — a whole ring or
        // data pool, tens of megabytes, most of which a small message never
        // reaches.

        auto *seg = new SharedMemorySegment();
        seg->impl_ = new Impl{hMap, mapped, size, name, created};
        return seg;
    }

    SharedMemorySegment *SharedMemorySegment::openExistingNamed(const std::string &name)
    {
        HANDLE hMap = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        if (!hMap)
            return nullptr;

        // A view of no stated size extends to the end of the object.
        void *mapped = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        if (!mapped)
        {
            CloseHandle(hMap);
            return nullptr;
        }

        // How far that is, the view itself says — in whole pages.
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(mapped, &info, sizeof(info)) == 0)
        {
            UnmapViewOfFile(mapped);
            CloseHandle(hMap);
            return nullptr;
        }

        auto *seg = new SharedMemorySegment();
        seg->impl_ = new Impl{hMap, mapped, static_cast<size_t>(info.RegionSize), name, false};
        return seg;
    }

    SharedMemorySegment::~SharedMemorySegment()
    {
        if (impl_)
        {
            if (impl_->mapped)
                UnmapViewOfFile(impl_->mapped);
            if (impl_->hMap)
                CloseHandle(impl_->hMap);
            delete impl_;
        }
    }

    void *SharedMemorySegment::data() { return impl_ ? impl_->mapped : nullptr; }
    const void *SharedMemorySegment::data() const { return impl_ ? impl_->mapped : nullptr; }
    size_t SharedMemorySegment::size() const { return impl_ ? impl_->sz : 0; }


    bool SharedMemorySegment::wasCreated() const { return impl_ && impl_->created; }

    void SharedMemorySegment::unlink()
    {
        // Windows file mappings are reference-counted; they disappear
        // automatically when the last handle is closed.  Nothing to do here.
    }


    void SharedMemorySegment::removeNamed(const std::string &) {}

    bool SharedMemorySegment::roomFor(size_t) { return true; } // creating fails by itself here

    std::vector<std::string> listSharedMemory(const std::string &)
    {
        return {}; // nothing outlives its users here
    }

} // namespace lux::communication::platform
