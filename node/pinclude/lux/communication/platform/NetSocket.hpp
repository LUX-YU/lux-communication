#pragma once
/// The library's sockets: UDP (unicast and multicast), TCP connections and
/// TCP listeners, IPv4 only.  One implementation for every platform
/// (NetSocket.cpp); what differs between them is confined to NetSocketOs.hpp.
#include <chrono>
#include <cstddef>
#include <cstdint>

#include <lux/communication/platform/Ipv4.hpp>
#include <lux/communication/visibility.h>

namespace lux::communication::platform
{
#ifdef _WIN32
    using socket_t = uintptr_t; // SOCKET
    static constexpr socket_t kInvalidSocket = static_cast<socket_t>(~0);
#else
    using socket_t = int;
    static constexpr socket_t kInvalidSocket = -1;
#endif

    /// Start the platform's socket library (WSAStartup on Windows), once per
    /// process; it is never stopped.  Every socket here calls it itself;
    /// code that uses the socket API directly calls it first.
    LUX_COMMUNICATION_PUBLIC void netInit();

    /// One piece of a gathered send.
    struct IoVec
    {
        const void *base;
        size_t len;
    };

    /// The most pieces one gathered send takes.  More is refused, not cut.
    static constexpr int kMaxIoVec = 8;

    // ── UdpSocket ─────────────────────────────────────────────────────────────────

    /// A UDP socket.  Opened by bind() or open(); blocking unless
    /// setNonBlocking() says otherwise.
    class LUX_COMMUNICATION_PUBLIC UdpSocket
    {
    public:
        UdpSocket() = default;
        ~UdpSocket();

        UdpSocket(UdpSocket &&o) noexcept;
        UdpSocket &operator=(UdpSocket &&o) noexcept;

        UdpSocket(const UdpSocket &) = delete;
        UdpSocket &operator=(const UdpSocket &) = delete;

        /// Open the socket without binding it (the first send binds it to a
        /// free port).
        bool open();

        /// Open the socket and bind it to @p local (port 0: a free one).
        /// @p shared: other sockets may bind the same port as well — what
        /// several receivers of one multicast group on a machine need.
        /// Otherwise the port is this socket's alone.
        bool bind(Ipv4Endpoint local, bool shared = false);

        // ── options ──

        bool setNonBlocking(bool on);
        bool setRecvBufferSize(int bytes);
        bool setSendBufferSize(int bytes);

        /// Receive what is sent to @p group, on the interface of
        /// @p interface_address (any: the system's choice).
        bool joinGroup(Ipv4Address group, Ipv4Address interface_address);
        /// Send multicast out of the interface of @p interface_address.
        bool setMulticastInterface(Ipv4Address interface_address);
        /// Whether multicast we send comes back to this machine's receivers.
        bool setMulticastLoop(bool on);
        /// How many routers multicast we send may cross (1: this network).
        bool setMulticastTtl(int hops);

        // ── I/O ──

        /// Send one datagram.  Bytes sent, or -1.
        int sendTo(const void *data, size_t len, Ipv4Endpoint to);

        /// Send one datagram gathered from @p count pieces (at most kMaxIoVec).
        int sendToV(const IoVec *iov, int count, Ipv4Endpoint to);

        static constexpr int kNothing = -1;  ///< recvFrom(): none waiting (or the socket failed)
        static constexpr int kTooLarge = -2; ///< recvFrom(): one that did not fit; it is dropped

        /// Receive one datagram that fits @p max_len: its length, and who
        /// sent it in @p from.  kNothing or kTooLarge otherwise.
        int recvFrom(void *buf, size_t max_len, Ipv4Endpoint &from);

        /// Wait until a datagram is there to receive, at most @p timeout.
        bool waitReadable(std::chrono::milliseconds timeout);

        // ── accessors ──

        socket_t nativeFd() const { return sock_; }
        uint16_t localPort() const;
        bool isValid() const { return sock_ != kInvalidSocket; }
        void close();

    private:
        socket_t sock_ = kInvalidSocket;
    };

    // ── TcpSocket ─────────────────────────────────────────────────────────────────

    /// A TCP connection.  Non-blocking: nothing here waits for the other
    /// side, except waitWritable() / waitReadable(), for as long as told.
    class LUX_COMMUNICATION_PUBLIC TcpSocket
    {
    public:
        TcpSocket() = default;
        /// Take over @p fd, a connected socket, and make it non-blocking.
        explicit TcpSocket(socket_t fd);
        ~TcpSocket();

        TcpSocket(TcpSocket &&o) noexcept;
        TcpSocket &operator=(TcpSocket &&o) noexcept;

        TcpSocket(const TcpSocket &) = delete;
        TcpSocket &operator=(const TcpSocket &) = delete;

        /// How far a connectAsync() has got.
        enum class Connecting
        {
            InProgress,
            Done,
            Failed,
        };

        /// Start connecting to @p to and return at once.  Ask connectResult()
        /// how it went.
        Connecting connectAsync(Ipv4Endpoint to);

        /// Whether the connection started by connectAsync() stands.  Never
        /// waits.  After Failed the socket is closed.
        Connecting connectResult();

        // ── options ──

        bool setNoDelay(bool on); // TCP_NODELAY
        bool setSendBufferSize(int bytes);
        bool setRecvBufferSize(int bytes);

        // ── I/O ──

        /// The bytes taken (possibly fewer than given), 0 when none can be
        /// taken right now, -1 when the connection is broken.
        int trySend(const void *data, size_t len);
        /// The same, gathered from @p count pieces (at most kMaxIoVec).
        int trySendV(const IoVec *iov, int count);

        /// The bytes received, 0 when none are there right now, -1 when the
        /// connection is over (closed by the other side, or broken).
        int tryRecv(void *buf, size_t max_len);

        /// Wait until the socket can take data again, at most @p timeout.
        /// False when it could not by then, or the connection is broken.
        bool waitWritable(std::chrono::milliseconds timeout);
        /// Wait until there is something to receive (or the connection is
        /// over: tryRecv() says which), at most @p timeout.
        bool waitReadable(std::chrono::milliseconds timeout);

        // ── accessors ──

        socket_t nativeFd() const { return sock_; }
        bool isValid() const { return sock_ != kInvalidSocket; }
        void close();

    private:
        socket_t sock_ = kInvalidSocket;
    };

    // ── TcpListener ───────────────────────────────────────────────────────────────

    /// A listening TCP socket.  Non-blocking: accept() returns at once.
    class LUX_COMMUNICATION_PUBLIC TcpListener
    {
    public:
        TcpListener() = default;
        ~TcpListener();

        TcpListener(TcpListener &&o) noexcept;
        TcpListener &operator=(TcpListener &&o) noexcept;

        TcpListener(const TcpListener &) = delete;
        TcpListener &operator=(const TcpListener &) = delete;

        /// Listen on @p local (port 0: a free one).  The port is this
        /// listener's alone.
        bool listen(Ipv4Endpoint local, int backlog = 64);

        /// A connection that is waiting to be taken, or an invalid socket
        /// when there is none.
        TcpSocket accept();

        // ── accessors ──

        socket_t nativeFd() const { return sock_; }
        uint16_t localPort() const;
        bool isValid() const { return sock_ != kInvalidSocket; }
        void close();

    private:
        socket_t sock_ = kInvalidSocket;
    };

} // namespace lux::communication::platform
