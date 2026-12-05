#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include <lux/communication/platform/NetSocket.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::transport
{
    /// What a node's IO thread sleeps in: one wait for its sockets, for the
    /// wake channel ring writers in other processes use (a "source"), and
    /// for wakeup() from this process.
    ///
    /// Linux: epoll (sockets and sources are descriptors).
    /// Windows: an I/O completion port; data sockets by zero-byte overlapped
    /// reads, listening sockets and sources by a registered wait that posts
    /// to the port when their event is set.
    class LUX_COMMUNICATION_PUBLIC IoReactor
    {
    public:
        IoReactor();
        ~IoReactor();

        IoReactor(const IoReactor &) = delete;
        IoReactor &operator=(const IoReactor &) = delete;

        /// What a socket's callback is told.
        enum EventType : uint8_t
        {
            Readable = 1, ///< something to read (or, for a listener, to accept)
            Error = 4,    ///< the socket failed
        };

        using EventCallback = std::function<void(platform::socket_t fd, uint8_t events)>;

        /// Watch @p fd, a non-blocking socket, for something to read (or to
        /// accept); @p callback runs in pollOnce() each time there is.
        bool addFd(platform::socket_t fd, EventCallback callback);

        /// Stop watching @p fd.  A callback of it may still be running on
        /// the polling thread (IoThread::settle() waits for that).
        bool removeFd(platform::socket_t fd);

        /// Something else to wake for: on Linux a descriptor that becomes
        /// readable, on Windows an auto-reset event that is set.
#ifdef _WIN32
        using Source = void *;
        static constexpr Source kNoSource = nullptr;
#else
        using Source = int;
        static constexpr Source kNoSource = -1;
#endif
        using SourceCallback = std::function<void()>;

        /// Watch @p source; @p callback runs in pollOnce() each time it fires.
        bool addSource(Source source, SourceCallback callback);

        /// Stop watching @p source.  On return its callback is not running
        /// and will not run.
        bool removeSource(Source source);

        /// Wait for the sockets and sources, at most @p timeout, and run the
        /// callbacks of those that fired.  Returns how many did; 0 when
        /// woken by wakeup() or at the timeout.
        int pollOnce(std::chrono::milliseconds timeout);

        /// Make a pollOnce() under way (or the next one) return.  From any
        /// thread of this process.
        void wakeup();

        /// Number of sockets watched (sources not counted).
        size_t fdCount() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

} // namespace lux::communication::transport
