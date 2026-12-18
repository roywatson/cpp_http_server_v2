#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#ifdef __linux__
#include <sys/epoll.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/event.h>
#else
#error "Poller needs epoll (Linux) or kqueue (macOS, BSD)"
#endif

namespace http {

/// Which readiness events a descriptor is watched for. A bit mask.
enum class Interest : std::uint8_t {
    None = 0,
    Read = 1U << 0U,
    Write = 1U << 1U,
    ReadWrite = Read | Write,
};

[[nodiscard]] constexpr Interest operator|(Interest a, Interest b) noexcept {
    return static_cast<Interest>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

/// Whether `set` includes every bit of `bits`.
[[nodiscard]] constexpr bool has(Interest set, Interest bits) noexcept {
    return (static_cast<std::uint8_t>(set) & static_cast<std::uint8_t>(bits)) ==
           static_cast<std::uint8_t>(bits);
}

/// One readiness notification from Poller::wait().
struct PollEvent {
    /// The token the descriptor was registered with.
    std::uint64_t token;
    bool readable;
    bool writable;
    /// The peer closed its side or the connection failed. A read will
    /// report it, so callers can treat this like `readable`.
    bool hangup;
};

/// Waits for readiness on many descriptors at once: kqueue on macOS and the
/// BSDs, epoll on Linux, behind one interface. The backend is chosen at
/// compile time, so there is no virtual dispatch.
///
/// Notifications are level-triggered: a descriptor is reported on every
/// wait() for as long as it stays ready. That is simpler to use correctly
/// than edge-triggered mode, because a handler that doesn't read everything
/// available is simply woken again.
///
/// Each descriptor is registered with a caller-chosen 64-bit token, which
/// comes back in its events. Using a token that is never reused (rather than
/// the descriptor number, which the kernel reuses) means a stale event for a
/// closed connection can't be mistaken for one on a new connection that got
/// the same descriptor.
///
/// Not thread-safe: one thread owns a Poller.
class Poller {
public:
    /// Throws std::system_error if the kernel object can't be created.
    Poller();
    ~Poller();

    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;
    Poller(Poller&&) = delete;
    Poller& operator=(Poller&&) = delete;

    /// Starts watching `fd`. Throws std::system_error on failure.
    void add(int fd, Interest interest, std::uint64_t token);

    /// Starts watching `fd` for reading where other Pollers (on other
    /// threads) watch it too, such as a listening socket shared by several
    /// event loops. Where the platform can, readiness wakes only one of the
    /// pollers waiting on it rather than all of them (epoll's EPOLLEXCLUSIVE);
    /// kqueue wakes them all, and those that lose the race find nothing to
    /// do (see shared_wakes_one). Don't modify() a descriptor added this way.
    /// Throws std::system_error on failure.
    void add_shared(int fd, std::uint64_t token);

    /// Whether add_shared() wakes only one of the Pollers waiting on a
    /// descriptor (epoll) rather than all of them (kqueue).
#ifdef __linux__
    static constexpr bool shared_wakes_one = true;
#else
    static constexpr bool shared_wakes_one = false;
#endif

    /// Changes what `fd` is watched for. Throws std::system_error on failure.
    void modify(int fd, Interest interest, std::uint64_t token);

    /// Stops watching `fd`. Call before closing it. Never fails: a
    /// descriptor that is already gone is simply no longer watched.
    void remove(int fd) noexcept;

    /// Waits until at least one descriptor is ready or `timeout` passes
    /// (forever if nullopt), and fills `events` from the front. Returns how
    /// many events were stored; 0 means the timeout expired or a signal
    /// interrupted the wait. Throws std::system_error on failure.
    std::size_t wait(std::span<PollEvent> events, std::optional<std::chrono::milliseconds> timeout);

private:
#ifdef __linux__
    using NativeEvent = epoll_event;
#else
    using NativeEvent = struct kevent;
#endif

    int fd_{-1};
    std::vector<NativeEvent> native_events_; ///< Reused by wait() to avoid allocating.
};

} // namespace http
