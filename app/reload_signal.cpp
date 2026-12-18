#include "reload_signal.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace app {

namespace {

// The handler reaches the pipe through a global, as only lock-free atomics
// are safe for it to read.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<int> reload_pipe{-1};
static_assert(std::atomic<int>::is_always_lock_free);

/// The byte that asks for a reload, and the one that stops the thread.
constexpr char reload_byte = 'r';
constexpr char stop_byte = 's';

extern "C" void handle_reload_signal(int /*signal*/) {
    // Only async-signal-safe calls: an atomic load and write(). The pipe is
    // non-blocking, so a full pipe (reloads already pending) drops the byte
    // rather than block.
    const int saved_errno = errno;
    if (const int fd = reload_pipe.load(); fd >= 0) {
        // A failed write means the pipe is full, so a reload is already
        // pending. (GCC's _FORTIFY_SOURCE won't accept a cast to void here.)
        [[maybe_unused]] const ssize_t written = ::write(fd, &reload_byte, 1);
    }
    errno = saved_errno;
}

[[noreturn]] void fail(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}

/// Marks `fd` close-on-exec and, if `non_blocking`, non-blocking.
// NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): fcntl is the only way
void set_flags(int fd, bool non_blocking) {
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        fail("fcntl(F_SETFD)");
    }
    if (!non_blocking) {
        return;
    }
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL,
                             static_cast<int>(static_cast<unsigned>(flags) |
                                              static_cast<unsigned>(O_NONBLOCK))) != 0) {
        fail("fcntl(F_SETFL)");
    }
}

// NOLINTEND(cppcoreguidelines-pro-type-vararg)

} // namespace

ReloadSignal::ReloadSignal(std::function<void()> on_reload)
    : on_reload_{std::move(on_reload)} {
    std::array<int, 2> fds{-1, -1};
    if (::pipe(fds.data()) != 0) {
        fail("pipe");
    }
    read_fd_ = fds[0];
    write_fd_ = fds[1];
    const auto close_pipe = [this] {
        ::close(read_fd_);
        ::close(write_fd_);
    };
    try {
        set_flags(read_fd_, false);
        set_flags(write_fd_, true);
    } catch (...) {
        close_pipe();
        throw;
    }

    int expected = -1;
    if (!reload_pipe.compare_exchange_strong(expected, write_fd_)) {
        close_pipe();
        throw std::logic_error("only one ReloadSignal may exist at a time");
    }

    struct sigaction action{};
    action.sa_handler = handle_reload_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    if (::sigaction(SIGHUP, &action, &previous_) != 0) {
        const int error = errno;
        reload_pipe.store(-1);
        close_pipe();
        throw std::system_error(error, std::generic_category(), "sigaction");
    }

    // Started last, so the destructor's cleanup only runs for a complete
    // object.
    try {
        thread_ = std::jthread{[this] { run(); }};
    } catch (...) {
        ::sigaction(SIGHUP, &previous_, nullptr);
        reload_pipe.store(-1);
        close_pipe();
        throw;
    }
}

ReloadSignal::~ReloadSignal() {
    // Restore the handler and forget the pipe before closing it, so a late
    // signal never writes to a closed (or reused) descriptor.
    ::sigaction(SIGHUP, &previous_, nullptr);
    reload_pipe.store(-1);

    // Tell the thread to stop. The pipe is non-blocking: if it is full, the
    // thread has bytes to read anyway, and keeps reading until it finds
    // this one, so retry until it fits.
    while (::write(write_fd_, &stop_byte, 1) != 1 && (errno == EAGAIN || errno == EINTR)) {
        std::this_thread::yield();
    }
    thread_.join();
    ::close(read_fd_);
    ::close(write_fd_);
}

void ReloadSignal::run() const {
    std::array<char, 64> buffer{};
    for (;;) {
        const ssize_t n = ::read(read_fd_, buffer.data(), buffer.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return; // Can't happen while the write end is open.
        }
        // Every byte read is a reload request but the stop byte. Several
        // requests read at once mean one reload.
        const std::string_view bytes{buffer.data(), static_cast<std::size_t>(n)};
        if (bytes.find(stop_byte) != std::string_view::npos) {
            return;
        }
        try {
            on_reload_();
        } catch (...) { // NOLINT(bugprone-empty-catch): on_reload reports its own errors
        }
    }
}

} // namespace app
