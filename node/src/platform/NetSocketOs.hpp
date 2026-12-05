#pragma once
/// What the socket API does differently on Windows and on POSIX systems, and
/// nothing else: NetSocket.cpp is written against this and the calls the two
/// share (socket, bind, setsockopt, connect, listen, accept, sendto, recv...).
#include <lux/communication/platform/NetSocket.hpp>


#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace lux::communication::platform::os
{
#ifdef _WIN32
    using addr_len_t = int;
    /// Flags for every send: none needed (Windows raises no SIGPIPE).
    constexpr int kSendFlags = 0;
    using io_len_t = int;
#else
    using addr_len_t = socklen_t;
    /// Flags for every send: a broken connection is an error, not a signal.
    constexpr int kSendFlags = MSG_NOSIGNAL;
    using io_len_t = size_t;
#endif

    /// What a failed call ran into.
    enum class Failure
    {
        WouldBlock,  ///< nothing to do right now (non-blocking)
        InProgress,  ///< a connect is under way
        Interrupted, ///< a signal came; try again
        TooLarge,    ///< a datagram did not fit the buffer
        Other,
    };

    inline Failure lastFailure()
    {
#ifdef _WIN32
        switch (::WSAGetLastError())
        {
        case WSAEWOULDBLOCK: return Failure::WouldBlock;
        case WSAEINPROGRESS: return Failure::InProgress;
        case WSAEINTR: return Failure::Interrupted;
        case WSAEMSGSIZE: return Failure::TooLarge;
        default: return Failure::Other;
        }
#else
        switch (errno)
        {
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
            return Failure::WouldBlock;
        case EINPROGRESS: return Failure::InProgress;
        case EINTR: return Failure::Interrupted;
        case EMSGSIZE: return Failure::TooLarge;
        default: return Failure::Other;
        }
#endif
    }

    /// A new IPv4 socket of @p type (SOCK_DGRAM, SOCK_STREAM), or kInvalidSocket.
    inline socket_t openSocket(int type)
    {
        netInit();
        const int protocol = type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
#ifdef _WIN32
        const SOCKET s = ::socket(AF_INET, type, protocol);
        return s == INVALID_SOCKET ? kInvalidSocket : static_cast<socket_t>(s);
#else
        const int s = ::socket(AF_INET, type | SOCK_CLOEXEC, protocol);
        return s < 0 ? kInvalidSocket : s;
#endif
    }

    inline void closeSocket(socket_t s)
    {
#ifdef _WIN32
        ::closesocket(static_cast<SOCKET>(s));
#else
        ::close(s);
#endif
    }

    inline bool setNonBlocking(socket_t s, bool on)
    {
#ifdef _WIN32
        u_long mode = on ? 1 : 0;
        return ::ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &mode) == 0;
#else
        const int flags = ::fcntl(s, F_GETFL, 0);
        if (flags < 0)
            return false;
        return ::fcntl(s, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
#endif
    }

    /// A socket option, whatever its type.
    template <typename T>
    bool setOption(socket_t s, int level, int name, const T &value)
    {
        return ::setsockopt(static_cast<decltype(::socket(0, 0, 0))>(s), level, name,
                            reinterpret_cast<const char *>(&value), sizeof(value)) == 0;
    }

    /// Bind @p s so that no other socket can take its port while it has it
    /// (on POSIX systems that is the rule already).
    inline bool claimPortAlone(socket_t s)
    {
#ifdef _WIN32
        return setOption(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, BOOL{TRUE});
#else
        (void)s;
        return true;
#endif
    }

    /// Let a listener take its port again while connections it had are
    /// still winding down.  (Windows does that without being asked, and
    /// SO_REUSEADDR there would let another program take the port.)
    inline bool reuseListeningPort(socket_t s)
    {
#ifdef _WIN32
        return claimPortAlone(s);
#else
        return setOption(s, SOL_SOCKET, SO_REUSEADDR, int{1});
#endif
    }

    /// A socket just accepted from a listener that is watched with
    /// WSAEventSelect (the Windows reactor does that) takes over that
    /// association; it is not wanted on a data socket.
    inline void forgetInheritedEvents(socket_t s)
    {
#ifdef _WIN32
        WSAEventSelect(static_cast<SOCKET>(s), nullptr, 0);
#else
        (void)s;
#endif
    }

    /// Send @p count pieces as one datagram to @p to, or on the connection
    /// (@p to null).  Bytes sent, or -1.
    inline int sendVector(socket_t s, const IoVec *iov, int count, const sockaddr_in *to)
    {
        if (count < 0 || count > kMaxIoVec)
            return -1;
#ifdef _WIN32
        WSABUF bufs[kMaxIoVec];
        for (int i = 0; i < count; ++i)
        {
            bufs[i].buf = const_cast<char *>(static_cast<const char *>(iov[i].base));
            bufs[i].len = static_cast<ULONG>(iov[i].len);
        }
        DWORD sent = 0;
        const int rc = to ? ::WSASendTo(static_cast<SOCKET>(s), bufs, static_cast<DWORD>(count), &sent, 0,
                                        reinterpret_cast<const sockaddr *>(to), sizeof(*to), nullptr, nullptr)
                          : ::WSASend(static_cast<SOCKET>(s), bufs, static_cast<DWORD>(count), &sent, 0,
                                      nullptr, nullptr);
        return rc == 0 ? static_cast<int>(sent) : -1;
#else
        iovec vecs[kMaxIoVec];
        for (int i = 0; i < count; ++i)
        {
            vecs[i].iov_base = const_cast<void *>(iov[i].base);
            vecs[i].iov_len = iov[i].len;
        }
        msghdr msg{};
        msg.msg_name = const_cast<sockaddr_in *>(to);
        msg.msg_namelen = to ? sizeof(*to) : 0;
        msg.msg_iov = vecs;
        msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(count);
        return static_cast<int>(::sendmsg(s, &msg, kSendFlags));
#endif
    }

    /// Receive one datagram into @p buf.  Its length, or -1 (lastFailure()
    /// says why: TooLarge when it did not fit, and was dropped).
    inline int receiveDatagram(socket_t s, void *buf, size_t max_len, sockaddr_in &from)
    {
#ifdef _WIN32
        addr_len_t len = sizeof(from);
        return ::recvfrom(static_cast<SOCKET>(s), static_cast<char *>(buf), static_cast<int>(max_len), 0,
                          reinterpret_cast<sockaddr *>(&from), &len); // WSAEMSGSIZE when cut
#else
        iovec vec{buf, max_len};
        msghdr msg{};
        msg.msg_name = &from;
        msg.msg_namelen = sizeof(from);
        msg.msg_iov = &vec;
        msg.msg_iovlen = 1;
        const ssize_t n = ::recvmsg(s, &msg, 0);
        if (n >= 0 && (msg.msg_flags & MSG_TRUNC))
        {
            errno = EMSGSIZE;
            return -1;
        }
        return static_cast<int>(n);
#endif
    }

    /// What waitFor() found.
    enum Ready : unsigned
    {
        kReadable = 1,
        kWritable = 2,
        kBroken = 4, ///< an error is pending on the socket (a failed connect, say)
    };

    /// Wait at most @p timeout_ms for @p wanted (kReadable / kWritable) on
    /// @p s.  The Ready bits that hold, 0 when none did by then.
    inline unsigned waitFor(socket_t s, unsigned wanted, int timeout_ms)
    {
#ifdef _WIN32
        // select() rather than WSAPoll(): before Windows 10 2004 WSAPoll did
        // not report a failed connect.
        const SOCKET sock = static_cast<SOCKET>(s);
        fd_set readable, writable, failed;
        FD_ZERO(&readable);
        FD_ZERO(&writable);
        FD_ZERO(&failed);
        if (wanted & kReadable)
            FD_SET(sock, &readable);
        if (wanted & kWritable)
            FD_SET(sock, &writable);
        FD_SET(sock, &failed);
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        const int n = ::select(0, &readable, &writable, &failed, &tv);
        if (n < 0)
            return kBroken;
        unsigned ready = 0;
        if (FD_ISSET(sock, &readable))
            ready |= kReadable;
        if (FD_ISSET(sock, &writable))
            ready |= kWritable;
        if (FD_ISSET(sock, &failed))
            ready |= kBroken;
        return ready;
#else
        pollfd pfd{s, static_cast<short>(((wanted & kReadable) ? POLLIN : 0) | ((wanted & kWritable) ? POLLOUT : 0)), 0};
        const int n = ::poll(&pfd, 1, timeout_ms);
        if (n < 0)
            return errno == EINTR ? 0 : kBroken;
        unsigned ready = 0;
        if (pfd.revents & POLLIN)
            ready |= kReadable;
        if (pfd.revents & POLLOUT)
            ready |= kWritable;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
            ready |= kBroken;
        return ready;
#endif
    }

} // namespace lux::communication::platform::os
