#include "lux/communication/platform/NetSocket.hpp"
#include "NetSocketOs.hpp"

#include <cstring>
#include <mutex>
#include <utility>

namespace lux::communication::platform
{
    void netInit()
    {
#ifdef _WIN32
        static std::once_flag started;
        std::call_once(started, []
                       {
                           WSADATA wsa{};
                           (void)::WSAStartup(MAKEWORD(2, 2), &wsa); // a failure shows as sockets that cannot be opened
                       });
#endif
    }

    namespace
    {
        sockaddr_in toSockaddr(Ipv4Endpoint ep)
        {
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = htons(ep.port);
            std::memcpy(&sa.sin_addr, ep.addr.bytes.data(), 4);
            return sa;
        }

        Ipv4Endpoint fromSockaddr(const sockaddr_in &sa)
        {
            Ipv4Endpoint ep;
            std::memcpy(ep.addr.bytes.data(), &sa.sin_addr, 4);
            ep.port = ntohs(sa.sin_port);
            return ep;
        }

        in_addr toInAddr(Ipv4Address a)
        {
            in_addr in{};
            std::memcpy(&in, a.bytes.data(), 4);
            return in;
        }

        uint16_t portOf(socket_t s)
        {
            sockaddr_in sa{};
            os::addr_len_t len = sizeof(sa);
            if (s == kInvalidSocket || ::getsockname(s, reinterpret_cast<sockaddr *>(&sa), &len) != 0)
                return 0;
            return ntohs(sa.sin_port);
        }

        bool bindTo(socket_t s, Ipv4Endpoint local)
        {
            const sockaddr_in sa = toSockaddr(local);
            return ::bind(s, reinterpret_cast<const sockaddr *>(&sa), sizeof(sa)) == 0;
        }

        void closeIf(socket_t &s)
        {
            if (s != kInvalidSocket)
            {
                os::closeSocket(s);
                s = kInvalidSocket;
            }
        }

        /// A send that may take only part, or nothing: in trySend()'s terms.
        int tried(int n)
        {
            if (n >= 0)
                return n;
            const auto why = os::lastFailure();
            return (why == os::Failure::WouldBlock || why == os::Failure::Interrupted) ? 0 : -1;
        }
    } // namespace

    // ═════════════════════════════════════════════════════════════════════════════
    // UdpSocket
    // ═════════════════════════════════════════════════════════════════════════════

    UdpSocket::~UdpSocket() { close(); }

    UdpSocket::UdpSocket(UdpSocket &&o) noexcept : sock_(std::exchange(o.sock_, kInvalidSocket)) {}

    UdpSocket &UdpSocket::operator=(UdpSocket &&o) noexcept
    {
        if (this != &o)
        {
            close();
            sock_ = std::exchange(o.sock_, kInvalidSocket);
        }
        return *this;
    }

    bool UdpSocket::open()
    {
        if (sock_ == kInvalidSocket)
            sock_ = os::openSocket(SOCK_DGRAM);
        return sock_ != kInvalidSocket;
    }

    bool UdpSocket::bind(Ipv4Endpoint local, bool shared)
    {
        close();
        if (!open())
            return false;
        const bool exclusive = shared ? os::setOption(sock_, SOL_SOCKET, SO_REUSEADDR, int{1})
                                      : os::claimPortAlone(sock_);
        if (!exclusive || !bindTo(sock_, local))
        {
            close();
            return false;
        }
        return true;
    }

    bool UdpSocket::setNonBlocking(bool on) { return isValid() && os::setNonBlocking(sock_, on); }

    bool UdpSocket::setRecvBufferSize(int bytes) { return isValid() && os::setOption(sock_, SOL_SOCKET, SO_RCVBUF, bytes); }

    bool UdpSocket::setSendBufferSize(int bytes) { return isValid() && os::setOption(sock_, SOL_SOCKET, SO_SNDBUF, bytes); }

    bool UdpSocket::joinGroup(Ipv4Address group, Ipv4Address interface_address)
    {
        ip_mreq req{};
        req.imr_multiaddr = toInAddr(group);
        req.imr_interface = toInAddr(interface_address);
        return isValid() && os::setOption(sock_, IPPROTO_IP, IP_ADD_MEMBERSHIP, req);
    }

    bool UdpSocket::setMulticastInterface(Ipv4Address interface_address)
    {
        return open() && os::setOption(sock_, IPPROTO_IP, IP_MULTICAST_IF, toInAddr(interface_address));
    }

    bool UdpSocket::setMulticastLoop(bool on)
    {
        // An int on POSIX systems (Linux takes a byte as well), a DWORD on Windows.
#ifdef _WIN32
        const DWORD value = on ? 1 : 0;
#else
        const int value = on ? 1 : 0;
#endif
        return open() && os::setOption(sock_, IPPROTO_IP, IP_MULTICAST_LOOP, value);
    }

    bool UdpSocket::setMulticastTtl(int hops)
    {
#ifdef _WIN32
        const DWORD value = static_cast<DWORD>(hops);
#else
        const int value = hops;
#endif
        return open() && os::setOption(sock_, IPPROTO_IP, IP_MULTICAST_TTL, value);
    }

    int UdpSocket::sendTo(const void *data, size_t len, Ipv4Endpoint to)
    {
        const IoVec one{data, len};
        return sendToV(&one, 1, to);
    }

    int UdpSocket::sendToV(const IoVec *iov, int count, Ipv4Endpoint to)
    {
        if (!open())
            return -1;
        const sockaddr_in sa = toSockaddr(to);
        return os::sendVector(sock_, iov, count, &sa);
    }

    int UdpSocket::recvFrom(void *buf, size_t max_len, Ipv4Endpoint &from)
    {
        if (!isValid())
            return kNothing;
        sockaddr_in sa{};
        const int n = os::receiveDatagram(sock_, buf, max_len, sa);
        if (n < 0)
            return os::lastFailure() == os::Failure::TooLarge ? kTooLarge : kNothing;
        from = fromSockaddr(sa);
        return n;
    }

    bool UdpSocket::waitReadable(std::chrono::milliseconds timeout)
    {
        return isValid() && (os::waitFor(sock_, os::kReadable, static_cast<int>(timeout.count())) & os::kReadable);
    }

    uint16_t UdpSocket::localPort() const { return portOf(sock_); }

    void UdpSocket::close() { closeIf(sock_); }

    // ═════════════════════════════════════════════════════════════════════════════
    // TcpSocket
    // ═════════════════════════════════════════════════════════════════════════════

    TcpSocket::TcpSocket(socket_t fd) : sock_(fd)
    {
        if (isValid() && !os::setNonBlocking(sock_, true))
            close();
    }

    TcpSocket::~TcpSocket() { close(); }

    TcpSocket::TcpSocket(TcpSocket &&o) noexcept : sock_(std::exchange(o.sock_, kInvalidSocket)) {}

    TcpSocket &TcpSocket::operator=(TcpSocket &&o) noexcept
    {
        if (this != &o)
        {
            close();
            sock_ = std::exchange(o.sock_, kInvalidSocket);
        }
        return *this;
    }

    TcpSocket::Connecting TcpSocket::connectAsync(Ipv4Endpoint to)
    {
        close();
        sock_ = os::openSocket(SOCK_STREAM);
        if (!isValid() || !os::setNonBlocking(sock_, true))
        {
            close();
            return Connecting::Failed;
        }

        const sockaddr_in sa = toSockaddr(to);
        if (::connect(sock_, reinterpret_cast<const sockaddr *>(&sa), sizeof(sa)) == 0)
            return Connecting::Done; // the same machine can answer that fast
        switch (os::lastFailure())
        {
        case os::Failure::InProgress:
        case os::Failure::WouldBlock: // how Windows says "in progress"
        case os::Failure::Interrupted:
            return Connecting::InProgress;
        default:
            close();
            return Connecting::Failed;
        }
    }

    TcpSocket::Connecting TcpSocket::connectResult()
    {
        if (!isValid())
            return Connecting::Failed;

        // Writable is how a finished connect shows, whichever way it went;
        // SO_ERROR says which.
        const unsigned ready = os::waitFor(sock_, os::kWritable, 0);
        if (ready == 0)
            return Connecting::InProgress;

        int err = 0;
        os::addr_len_t len = sizeof(err);
        if ((ready & os::kBroken) || !(ready & os::kWritable) ||
            ::getsockopt(sock_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&err), &len) != 0 || err != 0)
        {
            close();
            return Connecting::Failed;
        }
        return Connecting::Done;
    }

    bool TcpSocket::setNoDelay(bool on) { return isValid() && os::setOption(sock_, IPPROTO_TCP, TCP_NODELAY, int{on ? 1 : 0}); }

    bool TcpSocket::setSendBufferSize(int bytes) { return isValid() && os::setOption(sock_, SOL_SOCKET, SO_SNDBUF, bytes); }

    bool TcpSocket::setRecvBufferSize(int bytes) { return isValid() && os::setOption(sock_, SOL_SOCKET, SO_RCVBUF, bytes); }

    int TcpSocket::trySend(const void *data, size_t len)
    {
        if (!isValid())
            return -1;
        return tried(static_cast<int>(::send(sock_, static_cast<const char *>(data),
                                             static_cast<os::io_len_t>(len), os::kSendFlags)));
    }

    int TcpSocket::trySendV(const IoVec *iov, int count)
    {
        if (!isValid())
            return -1;
        return tried(os::sendVector(sock_, iov, count, nullptr));
    }

    int TcpSocket::tryRecv(void *buf, size_t max_len)
    {
        if (!isValid())
            return -1;
        const int n = static_cast<int>(::recv(sock_, static_cast<char *>(buf), static_cast<os::io_len_t>(max_len), 0));
        if (n > 0)
            return n;
        if (n == 0)
            return max_len == 0 ? 0 : -1; // closed by the other side
        const auto why = os::lastFailure();
        return (why == os::Failure::WouldBlock || why == os::Failure::Interrupted) ? 0 : -1;
    }

    bool TcpSocket::waitWritable(std::chrono::milliseconds timeout)
    {
        if (!isValid())
            return false;
        const unsigned ready = os::waitFor(sock_, os::kWritable, static_cast<int>(timeout.count()));
        return (ready & os::kWritable) && !(ready & os::kBroken);
    }

    bool TcpSocket::waitReadable(std::chrono::milliseconds timeout)
    {
        return isValid() && os::waitFor(sock_, os::kReadable, static_cast<int>(timeout.count())) != 0;
    }

    void TcpSocket::close() { closeIf(sock_); }

    // ═════════════════════════════════════════════════════════════════════════════
    // TcpListener
    // ═════════════════════════════════════════════════════════════════════════════

    TcpListener::~TcpListener() { close(); }

    TcpListener::TcpListener(TcpListener &&o) noexcept : sock_(std::exchange(o.sock_, kInvalidSocket)) {}

    TcpListener &TcpListener::operator=(TcpListener &&o) noexcept
    {
        if (this != &o)
        {
            close();
            sock_ = std::exchange(o.sock_, kInvalidSocket);
        }
        return *this;
    }

    bool TcpListener::listen(Ipv4Endpoint local, int backlog)
    {
        close();
        sock_ = os::openSocket(SOCK_STREAM);
        if (!isValid() || !os::reuseListeningPort(sock_) || !bindTo(sock_, local) ||
            ::listen(sock_, backlog) != 0 || !os::setNonBlocking(sock_, true))
        {
            close();
            return false;
        }
        return true;
    }

    TcpSocket TcpListener::accept()
    {
        if (!isValid())
            return TcpSocket{};
        const auto client = ::accept(sock_, nullptr, nullptr);
#ifdef _WIN32
        if (client == INVALID_SOCKET)
            return TcpSocket{};
#else
        if (client < 0)
            return TcpSocket{};
#endif
        os::forgetInheritedEvents(static_cast<socket_t>(client));
        return TcpSocket{static_cast<socket_t>(client)};
    }

    uint16_t TcpListener::localPort() const { return portOf(sock_); }

    void TcpListener::close() { closeIf(sock_); }

} // namespace lux::communication::platform
