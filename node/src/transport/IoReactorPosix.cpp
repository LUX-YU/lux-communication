#include "lux/communication/transport/IoReactor.hpp"

#include <mutex>
#include <unordered_map>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace lux::communication::transport
{
    // ═════════════════════════════════════════════════════════════════════════════
    // Linux: epoll, with an eventfd for wakeup()
    // ═════════════════════════════════════════════════════════════════════════════

    struct IoReactor::Impl
    {
        int epfd_ = -1;
        int wakeup_fd_ = -1;

        mutable std::mutex mutex_;
        std::unordered_map<int, EventCallback> fds_;
        std::unordered_map<int, SourceCallback> sources_;

        Impl()
        {
            epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
            wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            watch(wakeup_fd_);
        }

        ~Impl()
        {
            if (wakeup_fd_ >= 0)
                ::close(wakeup_fd_);
            if (epfd_ >= 0)
                ::close(epfd_);
        }

        bool watch(int fd)
        {
            epoll_event ev{};
            ev.events = EPOLLIN; // EPOLLERR and EPOLLHUP are reported anyway
            ev.data.fd = fd;
            return ::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) == 0;
        }

        void unwatch(int fd) { ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr); }

        bool addFd(int fd, EventCallback cb)
        {
            if (!watch(fd))
                return false;
            std::lock_guard lock(mutex_);
            fds_[fd] = std::move(cb);
            return true;
        }

        bool removeFd(int fd)
        {
            unwatch(fd);
            std::lock_guard lock(mutex_);
            return fds_.erase(fd) > 0;
        }

        bool addSource(int fd, SourceCallback cb)
        {
            if (!watch(fd))
                return false;
            std::lock_guard lock(mutex_);
            sources_[fd] = std::move(cb);
            return true;
        }

        bool removeSource(int fd)
        {
            unwatch(fd);
            std::lock_guard lock(mutex_);
            return sources_.erase(fd) > 0;
        }

        void doWakeup()
        {
            const uint64_t one = 1;
            (void)!::write(wakeup_fd_, &one, sizeof(one));
        }

        int pollOnce(std::chrono::milliseconds timeout)
        {
            constexpr int kMaxEvents = 64;
            epoll_event events[kMaxEvents];

            const int nready = ::epoll_wait(epfd_, events, kMaxEvents, static_cast<int>(timeout.count()));
            if (nready <= 0)
                return 0;

            int dispatched = 0;
            for (int i = 0; i < nready; ++i)
            {
                const int fd = events[i].data.fd;
                if (fd == wakeup_fd_)
                {
                    uint64_t count;
                    (void)!::read(wakeup_fd_, &count, sizeof(count));
                    continue;
                }

                uint8_t fired = 0;
                if (events[i].events & EPOLLIN)
                    fired |= IoReactor::Readable;
                if (events[i].events & (EPOLLERR | EPOLLHUP))
                    fired |= IoReactor::Error;

                // Copied out: a callback may remove itself, or another fd.
                EventCallback socket_cb;
                SourceCallback source_cb;
                {
                    std::lock_guard lock(mutex_);
                    if (auto it = fds_.find(fd); it != fds_.end())
                        socket_cb = it->second;
                    else if (auto s = sources_.find(fd); s != sources_.end())
                        source_cb = s->second;
                }
                if (socket_cb)
                {
                    socket_cb(fd, fired);
                    ++dispatched;
                }
                else if (source_cb)
                {
                    source_cb();
                    ++dispatched;
                }
            }
            return dispatched;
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
