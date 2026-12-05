#include "lux/communication/transport/IoReactor.hpp"

#include <memory>
#include <mutex>
#include <unordered_map>
#include <variant>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

namespace lux::communication::transport
{
    // =========================================================================
    // Windows: one I/O completion port, which is all pollOnce() waits on.
    //
    // * Data sockets (TCP, UDP) → a zero-byte overlapped read (a peek for
    //   UDP) completes on the port when there is something to read.
    // * Listening sockets      → WSAEventSelect(FD_ACCEPT) sets an event,
    //   and a wait registered with the thread pool for that event posts a
    //   packet to the port.  (A port cannot read on a listener.)
    // * Sources (the IO thread's wake channel) → the same registered wait.
    // * wakeup()               → a packet posted to the port.
    // =========================================================================

    namespace
    {
        constexpr ULONG_PTR kSocketKey = 0; ///< what data sockets are associated with
        constexpr ULONG_PTR kWakeupKey = 1;
        constexpr ULONG_PTR kWaitKey = 2; ///< a registered wait fired; the packet's byte count is its id

        /// Runs on a thread-pool wait thread each time its event is set
        /// (auto-reset: the wait takes the setting).
        struct RegisteredWait
        {
            HANDLE iocp = nullptr;
            DWORD id = 0;
            HANDLE wait = nullptr;

            static VOID CALLBACK fired(PVOID self, BOOLEAN /*timed_out*/)
            {
                auto *w = static_cast<RegisteredWait *>(self);
                PostQueuedCompletionStatus(w->iocp, w->id, kWaitKey, nullptr);
            }
        };
    }

    struct IoReactor::Impl
    {
        struct OverlappedEx
        {
            OVERLAPPED ov{};
            platform::socket_t fd;
        };

        struct FdContext
        {
            platform::socket_t fd;
            EventCallback callback;
            OverlappedEx read_ov;
            bool read_pending = false;
            bool closing = false;
            bool is_dgram = false;
            // A listener: the event FD_ACCEPT sets, and the wait for it.
            HANDLE accept_event = nullptr;
            DWORD wait_id = 0;

            FdContext(platform::socket_t f, EventCallback cb) : fd(f), callback(std::move(cb)) { read_ov.fd = f; }
        };

        /// What a registered wait stands for: a listener, or a source.
        using WaitTarget = std::variant<platform::socket_t, SourceCallback>;
        struct WaitEntry
        {
            std::unique_ptr<RegisteredWait> wait;
            WaitTarget target;
        };

        HANDLE iocp_ = nullptr;
        mutable std::mutex mutex_;
        std::unordered_map<platform::socket_t, std::unique_ptr<FdContext>> fds_;
        /// Contexts whose zero-byte read is still pending after removeFd():
        /// kept until it completes, so that its OVERLAPPED stays valid.
        std::vector<std::unique_ptr<FdContext>> graveyard_;
        std::unordered_map<DWORD, WaitEntry> waits_;
        std::unordered_map<Source, DWORD> sources_;
        DWORD next_wait_id_ = 1;

        Impl()
        {
            platform::netInit();
            iocp_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        }

        ~Impl()
        {
            std::vector<std::unique_ptr<RegisteredWait>> waits;
            {
                std::lock_guard lock(mutex_);
                for (auto &[id, entry] : waits_)
                    waits.push_back(std::move(entry.wait));
                waits_.clear();
            }
            for (auto &w : waits)
                UnregisterWaitEx(w->wait, INVALID_HANDLE_VALUE); // returns once its callback is not running

            {
                std::lock_guard lock(mutex_);
                for (auto &[fd, ctx] : fds_)
                {
                    if (ctx->accept_event)
                    {
                        WSAEventSelect(static_cast<SOCKET>(fd), nullptr, 0);
                        CloseHandle(ctx->accept_event);
                    }
                    else
                    {
                        CancelIoEx(reinterpret_cast<HANDLE>(fd), nullptr);
                    }
                }
                fds_.clear();
                graveyard_.clear();
            }
            if (iocp_)
                CloseHandle(iocp_);
        }

        // ── registered waits ───────────────────────────────────────────────

        /// With mutex_ held.  0 when the wait cannot be registered.
        DWORD registerWait(HANDLE event, WaitTarget target)
        {
            auto w = std::make_unique<RegisteredWait>();
            w->iocp = iocp_;
            w->id = next_wait_id_++;
            // The callback only posts a packet: it may run in the wait
            // thread itself, without a hop to a worker.
            if (!RegisterWaitForSingleObject(&w->wait, event, &RegisteredWait::fired, w.get(), INFINITE,
                                             WT_EXECUTEINWAITTHREAD))
                return 0;
            const DWORD id = w->id;
            waits_.emplace(id, WaitEntry{std::move(w), std::move(target)});
            return id;
        }

        /// Takes the wait out of the table (with mutex_ held); the caller
        /// unregisters it with the lock released.  A packet it posted
        /// already finds no entry, and is ignored.
        std::unique_ptr<RegisteredWait> takeWait(DWORD id)
        {
            auto it = waits_.find(id);
            if (it == waits_.end())
                return nullptr;
            auto w = std::move(it->second.wait);
            waits_.erase(it);
            return w;
        }

        static void unregister(std::unique_ptr<RegisteredWait> w)
        {
            if (w)
                UnregisterWaitEx(w->wait, INVALID_HANDLE_VALUE);
        }

        // ── sockets ────────────────────────────────────────────────────────

        bool postZeroRead(FdContext *ctx)
        {
            if (ctx->read_pending || ctx->closing || ctx->accept_event)
                return false;
            ZeroMemory(&ctx->read_ov.ov, sizeof(OVERLAPPED));
            WSABUF buf{0, nullptr};
            DWORD bytes = 0, flags = 0;
            int r;
            if (ctx->is_dgram)
            {
                flags = MSG_PEEK;
                r = WSARecvFrom(static_cast<SOCKET>(ctx->fd), &buf, 1, &bytes, &flags, nullptr, nullptr,
                                &ctx->read_ov.ov, nullptr);
            }
            else
            {
                r = WSARecv(static_cast<SOCKET>(ctx->fd), &buf, 1, &bytes, &flags, &ctx->read_ov.ov, nullptr);
            }
            if (r == 0 || (r == SOCKET_ERROR && WSAGetLastError() == WSA_IO_PENDING))
            {
                ctx->read_pending = true;
                return true;
            }
            return false;
        }

        bool addFd(platform::socket_t fd, EventCallback cb)
        {
            std::lock_guard lock(mutex_);
            if (fds_.count(fd))
                return false;

            auto ctx = std::make_unique<FdContext>(fd, std::move(cb));

            int socktype = 0;
            int optlen = sizeof(socktype);
            getsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_TYPE, reinterpret_cast<char *>(&socktype), &optlen);
            ctx->is_dgram = (socktype == SOCK_DGRAM);

            BOOL listening = FALSE;
            if (!ctx->is_dgram)
            {
                int alen = sizeof(listening);
                getsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_ACCEPTCONN, reinterpret_cast<char *>(&listening),
                           &alen);
            }

            if (listening)
            {
                ctx->accept_event = CreateEventW(nullptr, /*bManualReset=*/FALSE, /*bInitialState=*/FALSE, nullptr);
                if (!ctx->accept_event)
                    return false;
                if (WSAEventSelect(static_cast<SOCKET>(fd), ctx->accept_event, FD_ACCEPT) != 0 ||
                    (ctx->wait_id = registerWait(ctx->accept_event, WaitTarget{fd})) == 0)
                {
                    WSAEventSelect(static_cast<SOCKET>(fd), nullptr, 0);
                    CloseHandle(ctx->accept_event);
                    return false;
                }
                fds_[fd] = std::move(ctx);
                return true;
            }

            if (!CreateIoCompletionPort(reinterpret_cast<HANDLE>(fd), iocp_, kSocketKey, 0))
                return false;
            auto *raw = ctx.get();
            fds_[fd] = std::move(ctx);
            postZeroRead(raw);
            return true;
        }

        bool removeFd(platform::socket_t fd)
        {
            std::unique_ptr<RegisteredWait> wait;
            HANDLE accept_event = nullptr;
            {
                std::lock_guard lock(mutex_);
                auto it = fds_.find(fd);
                if (it == fds_.end())
                    return false;

                auto *ctx = it->second.get();
                ctx->closing = true;
                if (ctx->accept_event)
                {
                    wait = takeWait(ctx->wait_id);
                    accept_event = ctx->accept_event;
                }
                else
                {
                    CancelIoEx(reinterpret_cast<HANDLE>(fd), nullptr);
                    if (ctx->read_pending)
                        graveyard_.push_back(std::move(it->second));
                }
                fds_.erase(it);
            }
            if (accept_event)
            {
                unregister(std::move(wait));
                WSAEventSelect(static_cast<SOCKET>(fd), nullptr, 0);
                CloseHandle(accept_event);
            }
            return true;
        }

        // ── sources ────────────────────────────────────────────────────────

        bool addSource(Source source, SourceCallback cb)
        {
            std::lock_guard lock(mutex_);
            if (!source || sources_.count(source))
                return false;
            const DWORD id = registerWait(static_cast<HANDLE>(source), WaitTarget{std::move(cb)});
            if (id == 0)
                return false;
            sources_[source] = id;
            return true;
        }

        bool removeSource(Source source)
        {
            std::unique_ptr<RegisteredWait> wait;
            {
                std::lock_guard lock(mutex_);
                auto it = sources_.find(source);
                if (it == sources_.end())
                    return false;
                wait = takeWait(it->second);
                sources_.erase(it);
            }
            unregister(std::move(wait));
            return true;
        }

        // ── dispatch ───────────────────────────────────────────────────────

        /// A zero-byte read completed (or failed).
        bool dispatchRead(const OVERLAPPED_ENTRY &entry)
        {
            auto *ovex = reinterpret_cast<OverlappedEx *>(entry.lpOverlapped);
            const platform::socket_t fd = ovex->fd;

            EventCallback cb;
            uint8_t fired = Readable;
            {
                std::lock_guard lock(mutex_);
                auto it = fds_.find(fd);
                if (it == fds_.end() || &it->second->read_ov != ovex)
                {
                    // Left over from a removed socket: its context can go now.
                    std::erase_if(graveyard_, [ovex](const std::unique_ptr<FdContext> &g) { return &g->read_ov == ovex; });
                    return false;
                }
                auto *ctx = it->second.get();
                ctx->read_pending = false;
                if (ctx->closing)
                    return false;

                // The zero-byte peek on a datagram socket completes with a
                // truncation status when a datagram is there — the readiness
                // asked about, not a failure.  A real error shows in the
                // read the callback goes on to make.
                if (ovex->ov.Internal != 0 && !ctx->is_dgram)
                    fired = Error;
                cb = ctx->callback;
            }

            cb(fd, fired);

            if (fired == Readable)
            {
                std::lock_guard lock(mutex_);
                auto it = fds_.find(fd);
                if (it != fds_.end() && !it->second->closing)
                    postZeroRead(it->second.get());
            }
            return true;
        }

        /// A registered wait fired: a listener has connections, or a source
        /// was set.
        bool dispatchWait(DWORD id)
        {
            EventCallback socket_cb;
            SourceCallback source_cb;
            platform::socket_t fd{};
            {
                std::lock_guard lock(mutex_);
                auto it = waits_.find(id);
                if (it == waits_.end())
                    return false; // removed meanwhile
                if (const auto *listener = std::get_if<platform::socket_t>(&it->second.target))
                {
                    fd = *listener;
                    auto f = fds_.find(fd);
                    if (f == fds_.end() || f->second->closing)
                        return false;
                    socket_cb = f->second->callback;
                }
                else
                {
                    source_cb = std::get<SourceCallback>(it->second.target);
                }
            }
            if (socket_cb)
                socket_cb(fd, Readable);
            else if (source_cb)
                source_cb();
            return true;
        }

        int pollOnce(std::chrono::milliseconds timeout)
        {
            constexpr ULONG kMax = 64;
            OVERLAPPED_ENTRY entries[kMax];
            ULONG count = 0;
            if (!GetQueuedCompletionStatusEx(iocp_, entries, kMax, &count, static_cast<DWORD>(timeout.count()), FALSE))
                return 0; // timed out

            int dispatched = 0;
            for (ULONG i = 0; i < count; ++i)
            {
                switch (entries[i].lpCompletionKey)
                {
                case kWakeupKey:
                    break;
                case kWaitKey:
                    dispatched += dispatchWait(entries[i].dwNumberOfBytesTransferred) ? 1 : 0;
                    break;
                default:
                    if (entries[i].lpOverlapped)
                        dispatched += dispatchRead(entries[i]) ? 1 : 0;
                    break;
                }
            }
            return dispatched;
        }

        void doWakeup()
        {
            PostQueuedCompletionStatus(iocp_, 0, kWakeupKey, nullptr);
        }
    };

    // ── IoReactor forwarding ────────────────────────────────────────────────────

    IoReactor::IoReactor() : impl_(std::make_unique<Impl>()) {}
    IoReactor::~IoReactor() = default;

    bool IoReactor::addFd(platform::socket_t fd, EventCallback cb) { return impl_->addFd(fd, std::move(cb)); }
    bool IoReactor::removeFd(platform::socket_t fd) { return impl_->removeFd(fd); }
    bool IoReactor::addSource(Source source, SourceCallback cb) { return impl_->addSource(source, std::move(cb)); }
    bool IoReactor::removeSource(Source source) { return impl_->removeSource(source); }
    int IoReactor::pollOnce(std::chrono::milliseconds timeout) { return impl_->pollOnce(timeout); }
    void IoReactor::wakeup() { impl_->doWakeup(); }

    size_t IoReactor::fdCount() const
    {
        std::lock_guard lock(impl_->mutex_);
        return impl_->fds_.size();
    }

} // namespace lux::communication::transport
