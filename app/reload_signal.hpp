#pragma once

#include <csignal>
#include <functional>
#include <thread>

namespace app {

/// Calls `on_reload` on its own thread each time the process gets SIGHUP,
/// for as long as it exists: the conventional way to tell a server to
/// reload its configuration.
///
/// A signal handler may do almost nothing safely, and loading a
/// certificate is far from that, so the handler only writes a byte to a
/// pipe; the thread reads it and does the work. Signals that arrive while
/// `on_reload` runs are combined into one more call.
///
/// Only one instance may exist at a time, because signal handlers are
/// process-wide. The previous SIGHUP handler is restored on destruction,
/// which waits for a call in progress to finish.
class ReloadSignal {
public:
    /// Throws std::logic_error if another instance exists, and
    /// std::system_error if the pipe or the handler can't be set up.
    explicit ReloadSignal(std::function<void()> on_reload);
    ~ReloadSignal();

    ReloadSignal(const ReloadSignal&) = delete;
    ReloadSignal& operator=(const ReloadSignal&) = delete;
    ReloadSignal(ReloadSignal&&) = delete;
    ReloadSignal& operator=(ReloadSignal&&) = delete;

private:
    void run() const;

    std::function<void()> on_reload_;
    int read_fd_ = -1;
    int write_fd_ = -1;
    struct sigaction previous_{};
    std::jthread thread_;
};

} // namespace app
