#include <lux/communication/transport/ShmWake.hpp>

#include <new>

#include <lux/communication/platform/Process.hpp>
#include <lux/communication/platform/SharedMemory.hpp>
#include <lux/communication/transport/ShmNames.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace lux::communication::transport
{
    namespace
    {
        constexpr size_t kPageSize = 4096;

        std::string nextName()
        {
            static std::atomic<uint32_t> counter{0};
            return shmWakeName(platform::currentProcess(), counter.fetch_add(1, std::memory_order_relaxed));
        }

        // ── What the reactor waits on: an event on Windows, a socket elsewhere ──

#ifdef _WIN32
        std::string eventName(const std::string& name)
        {
            return "Local\\" + name + "_evt";
        }

        /// Auto-reset: a wake that comes before the wait is not lost, and
        /// the wait that sees it takes it.
        IoReactor::Source createSource(const std::string& name, std::string&)
        {
            return CreateEventA(nullptr, /*bManualReset=*/FALSE, /*bInitialState=*/FALSE, eventName(name).c_str());
        }

        IoReactor::Source openTarget(const std::string& name)
        {
            return OpenEventA(EVENT_MODIFY_STATE, FALSE, eventName(name).c_str());
        }

        void closeSource(IoReactor::Source source, const std::string&)
        {
            if (source)
                CloseHandle(static_cast<HANDLE>(source));
        }

        void closeTarget(IoReactor::Source target) { closeSource(target, {}); }

        void signal(IoReactor::Source target)
        {
            SetEvent(static_cast<HANDLE>(target));
        }

        void drainSource(IoReactor::Source) {} // auto-reset: the wait took it
#else
        /// Next to the shared memory, under a name of ours: reclaimed with it
        /// when its process dies without removing it.  A datagram socket and
        /// not a FIFO: writing to a FIFO whose reader is gone raises SIGPIPE
        /// in the writer; sending to a socket whose reader is gone fails.
        std::string socketPath(const std::string& name)
        {
            return "/dev/shm/" + shmWakeSocketName(name);
        }

        bool toAddress(const std::string& path, sockaddr_un& addr)
        {
            if (path.size() >= sizeof(addr.sun_path))
                return false;
            addr = {};
            addr.sun_family = AF_UNIX;
            std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
            return true;
        }

        IoReactor::Source createSource(const std::string& name, std::string& path)
        {
            path = socketPath(name);
            sockaddr_un addr;
            const int fd = toAddress(path, addr) ? ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0) : -1;
            if (fd >= 0)
            {
                ::unlink(path.c_str()); // left by an earlier process with our PID
                if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0)
                    return fd;
                ::close(fd);
            }
            path.clear();
            return IoReactor::kNoSource;
        }

        IoReactor::Source openTarget(const std::string& name)
        {
            sockaddr_un addr;
            if (!toAddress(socketPath(name), addr))
                return IoReactor::kNoSource;
            const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (fd < 0)
                return IoReactor::kNoSource;
            if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
            {
                ::close(fd);
                return IoReactor::kNoSource;
            }
            return fd;
        }

        void closeSource(IoReactor::Source source, const std::string& path)
        {
            if (source >= 0)
                ::close(source);
            if (!path.empty())
                ::unlink(path.c_str());
        }

        void closeTarget(IoReactor::Source target)
        {
            if (target >= 0)
                ::close(target);
        }

        void signal(IoReactor::Source target)
        {
            // A full queue (EAGAIN) holds wakes enough already; a reader that
            // is gone (ECONNREFUSED) needs none.
            const char byte = 1;
            (void)::send(target, &byte, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
        }

        void drainSource(IoReactor::Source source)
        {
            char buf[64];
            while (::recv(source, buf, sizeof(buf), MSG_DONTWAIT) >= 0)
            {
            }
        }
#endif
    }

    // ── Receiver ──

    ShmWakeReceiver::ShmWakeReceiver(bool shared)
    {
        if (!shared)
            return;

        std::string name = nextName();
        // A page of this name was left by an earlier process with our PID.
        platform::SharedMemorySegment::remove(name);
        page_ = platform::SharedMemorySegment::open(name, kPageSize, /*create=*/true);
        if (!page_)
            return;

        source_ = createSource(name, socket_path_);
        if (source_ == IoReactor::kNoSource)
        {
            // Nothing to sleep on that others could wake: stay within the
            // process, where the reactor's own wakeup does.
            page_->unlink();
            page_.reset();
            return;
        }
        words_ = new (page_->data()) WakeWords{};
        name_ = std::move(name);
    }

    ShmWakeReceiver::~ShmWakeReceiver()
    {
        closeSource(source_, socket_path_);
        if (page_)
        {
            page_->unlink();
            page_.reset();
        }
    }

    void ShmWakeReceiver::prepare()
    {
        words_->sleeping.store(1, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void ShmWakeReceiver::cancel()
    {
        words_->sleeping.store(0, std::memory_order_seq_cst);
    }

    void ShmWakeReceiver::drain()
    {
        if (source_ != IoReactor::kNoSource)
            drainSource(source_);
    }

    // ── Sender ──

    std::unique_ptr<ShmWakeSender> ShmWakeSender::open(const std::string& name)
    {
        // The name comes from another process: only ever one of ours, which
        // is also what keeps it from being a path somewhere else.
        if (!isShmWakeName(name))
            return nullptr;

        std::unique_ptr<ShmWakeSender> sender(new ShmWakeSender());
        sender->page_ = platform::SharedMemorySegment::open(name, kPageSize, /*create=*/false);
        if (!sender->page_)
            return nullptr;
        sender->words_ = static_cast<WakeWords*>(sender->page_->data());

        sender->target_ = openTarget(name);
        if (sender->target_ == IoReactor::kNoSource)
            return nullptr;
        return sender;
    }

    ShmWakeSender::~ShmWakeSender()
    {
        closeTarget(target_);
        page_.reset();
    }

    void ShmWakeSender::wakeIfSleeping()
    {
        if (words_->sleeping.load(std::memory_order_seq_cst) == 0)
            return;
        signal(target_);
    }
}
