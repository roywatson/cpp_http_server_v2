// The epoll backend of http::Poller, for Linux.

#include "http/poller.hpp"
#include "last_error.hpp"

#include <sys/epoll.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <system_error>
#include <unistd.h>

namespace http {

namespace {

[[nodiscard]] epoll_event make_event(Interest interest, std::uint64_t token) noexcept {
    epoll_event event{};
    // EPOLLRDHUP (a peer's half-close) only with reading: a client that has
    // shut down its sending side may still be reading the response, and
    // level-triggered, the half-close would wake a waiting writer on every
    // wait. A peer that is gone altogether is still reported, by EPOLLHUP
    // or EPOLLERR, which epoll always reports.
    if (has(interest, Interest::Read)) {
        event.events |= EPOLLIN | EPOLLRDHUP;
    }
    if (has(interest, Interest::Write)) {
        event.events |= EPOLLOUT;
    }
    event.data.u64 = token;
    return event;
}

void control(int epfd, int op, int fd, Interest interest, std::uint64_t token) {
    epoll_event event = make_event(interest, token);
    if (::epoll_ctl(epfd, op, fd, &event) != 0) {
        throw std::system_error(detail::last_error(), "epoll_ctl");
    }
}

} // namespace

Poller::Poller()
    : fd_{::epoll_create1(EPOLL_CLOEXEC)} {
    if (fd_ < 0) {
        throw std::system_error(detail::last_error(), "epoll_create1");
    }
}

Poller::~Poller() {
    static_cast<void>(::close(fd_));
}

void Poller::add(int fd, Interest interest, std::uint64_t token) {
    control(fd_, EPOLL_CTL_ADD, fd, interest, token);
}

void Poller::add_shared(int fd, std::uint64_t token) {
    // Without EPOLLEXCLUSIVE, every epoll instance watching `fd` wakes for
    // each new connection: the "thundering herd".
    epoll_event event{};
    event.events = EPOLLIN | EPOLLEXCLUSIVE;
    event.data.u64 = token;
    if (::epoll_ctl(fd_, EPOLL_CTL_ADD, fd, &event) != 0) {
        throw std::system_error(detail::last_error(), "epoll_ctl");
    }
}

void Poller::modify(int fd, Interest interest, std::uint64_t token) {
    control(fd_, EPOLL_CTL_MOD, fd, interest, token);
}

void Poller::remove(int fd) noexcept {
    // Errors only mean the descriptor was already gone. (Kernels before 2.6.9
    // required a non-null event pointer here, hence the dummy.)
    epoll_event unused{};
    static_cast<void>(::epoll_ctl(fd_, EPOLL_CTL_DEL, fd, &unused));
}

std::size_t Poller::wait(std::span<PollEvent> events,
                         std::optional<std::chrono::milliseconds> timeout) {
    if (events.empty()) {
        return 0;
    }
    native_events_.resize(std::min<std::size_t>(events.size(), INT_MAX));

    int timeout_ms = -1;
    if (timeout) {
        timeout_ms = static_cast<int>(
            std::clamp<std::chrono::milliseconds::rep>(timeout->count(), 0, INT_MAX));
    }

    const int n = ::epoll_wait(fd_, native_events_.data(), static_cast<int>(native_events_.size()),
                               timeout_ms);
    if (n < 0) {
        if (errno == EINTR) {
            return 0;
        }
        throw std::system_error(detail::last_error(), "epoll_wait");
    }

    const auto count = static_cast<std::size_t>(n);
    for (std::size_t i = 0; i < count; ++i) {
        const epoll_event& native = native_events_[i];
        const std::uint32_t flags = native.events;
        events[i] = PollEvent{
            .token = native.data.u64,
            .readable = (flags & EPOLLIN) != 0,
            .writable = (flags & EPOLLOUT) != 0,
            .hangup = (flags & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) != 0,
        };
    }
    return count;
}

} // namespace http
