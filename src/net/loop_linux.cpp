// epoll backend of the event loop.
#ifdef __linux__

#include <sys/epoll.h>
#include <sys/eventfd.h>

#include <csignal>
#include <cstdlib>

#include "base/log.hpp"
#include "net/detail/loop_core.hpp"

namespace mn::net::detail {

namespace {
constexpr int kBatch = 256;
}

void LoopCore::platform_init() {
    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    evfd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (epfd_ < 0 || evfd_ < 0) {
        MN_ERROR("net", "epoll/eventfd creation failed: errno {}", errno);
        std::abort();  // the process cannot do any networking without it
    }
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.ptr = nullptr;  // marks the wake-up eventfd
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, evfd_, &ev) != 0) {
        MN_ERROR("net", "epoll_ctl(eventfd) failed: errno {}", errno);
        std::abort();
    }
}

void LoopCore::platform_shutdown() {
    graveyard_.clear();
    if (evfd_ >= 0) ::close(evfd_);
    if (epfd_ >= 0) ::close(epfd_);
    evfd_ = epfd_ = -1;
}

void LoopCore::wake() {
    if (evfd_ < 0) return;
    u64 one = 1;
    ssize_t r;
    do {
        r = ::write(evfd_, &one, sizeof(one));
    } while (r < 0 && errno == EINTR);
    // EAGAIN means the counter is saturated: the loop is already awake.
}

Error LoopCore::add_fd(int fd, IoObject& obj, u32 events) {
    epoll_event ev{};
    ev.events = events;
    ev.data.ptr = &obj;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) != 0) return socket_error(errno, "epoll_ctl(ADD)");
    return {};
}

void LoopCore::del_fd(int fd) {
    epoll_event ev{};
    ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, &ev);
}

void LoopCore::retire(IoObject& obj) { graveyard_.push_back(obj.shared_from_this()); }

void LoopCore::wait_and_dispatch(int timeout_ms) {
    epoll_event evs[kBatch];
    auto t0 = Clock::now();
    int n = ::epoll_wait(epfd_, evs, kBatch, timeout_ms);
    now_ = Clock::now();
    Counters::add(ctr.idle_us, static_cast<u64>(std::chrono::duration_cast<Micros>(now_ - t0).count()));
    if (n < 0) {
        if (errno != EINTR) MN_WARN("net", "epoll_wait failed: errno {}", errno);
        graveyard_.clear();
        return;
    }
    for (int i = 0; i < n; ++i) {
        auto* obj = static_cast<IoObject*>(evs[i].data.ptr);
        if (!obj) {
            u64 v;
            while (::read(evfd_, &v, sizeof(v)) > 0) {
            }
            continue;
        }
        obj->on_events(evs[i].events);
    }
    // Objects closed during this batch may be freed now.
    graveyard_.clear();
}

}  // namespace mn::net::detail

#endif  // __linux__
