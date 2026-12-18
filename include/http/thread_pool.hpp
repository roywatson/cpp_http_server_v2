#pragma once

#include <atomic>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace http {

/// A move-only, type-erased `void(std::stop_token)` callable.
///
/// std::function requires copyable targets, and std::move_only_function is
/// C++23. Tasks often own move-only resources (a connected Socket, for
/// example), so the pool needs its own small wrapper.
class Job {
public:
    Job() noexcept = default;

    /// Wraps any callable invocable as `f(std::stop_token)` or `f()`.
    template <typename F>
        requires(!std::same_as<std::remove_cvref_t<F>, Job>) &&
                (std::invocable<std::decay_t<F>&, std::stop_token> ||
                 std::invocable<std::decay_t<F>&>)
    // NOLINTNEXTLINE(bugprone-forwarding-reference-overload): constrained to exclude Job
    explicit Job(F&& f)
        : impl_{std::make_unique<Model<std::decay_t<F>>>(std::forward<F>(f))} {}

    void operator()(std::stop_token stop) { impl_->call(std::move(stop)); }

    explicit operator bool() const noexcept { return impl_ != nullptr; }

private:
    struct Concept {
        Concept() = default;
        Concept(const Concept&) = delete;
        Concept& operator=(const Concept&) = delete;
        Concept(Concept&&) = delete;
        Concept& operator=(Concept&&) = delete;
        virtual ~Concept() = default;
        virtual void call(std::stop_token stop) = 0;
    };

    template <typename F>
    struct Model final : Concept {
        explicit Model(F&& f)
            : fn{std::move(f)} {}

        explicit Model(const F& f)
            : fn{f} {}

        void call(std::stop_token stop) override {
            if constexpr (std::invocable<F&, std::stop_token>) {
                std::invoke(fn, std::move(stop));
            } else {
                std::invoke(fn);
            }
        }

        F fn;
    };

    std::unique_ptr<Concept> impl_;
};

/// A fixed set of worker threads that run tasks from a bounded FIFO queue.
///
/// - The queue is bounded, so a burst of work produces back-pressure
///   (try_submit() returns false) instead of unbounded memory growth.
/// - Each task receives its worker's std::stop_token. Destroying the pool
///   requests stop, so long-running tasks can notice and finish early.
/// - Destruction is graceful: tasks already queued are still run, then the
///   workers are joined.
/// - Tasks must not throw. An escaping exception calls std::terminate, as it
///   would for a std::thread. Handle errors inside the task.
class ThreadPool {
public:
    /// Starts `threads` workers (at least one) with room for `queue_capacity`
    /// waiting tasks (at least one).
    ThreadPool(std::size_t threads, std::size_t queue_capacity);

    /// Requests stop, runs the remaining queued tasks, and joins the workers.
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    /// Queues `f` unless the queue is full or the pool is stopping.
    ///
    /// `f` is only moved from when this returns true, so on failure the
    /// caller still owns it and its resources (e.g. to reject a connection).
    template <typename F>
    [[nodiscard]] bool try_submit(F&& f) {
        {
            const std::scoped_lock lock{mutex_};
            if (stopping_ || queue_.size() >= capacity_) {
                return false;
            }
            queue_.emplace_back(std::forward<F>(f));
            queued_.store(queue_.size(), std::memory_order_relaxed);
            // Counted before the lock is released: from then on a worker
            // may take the task, finish it and count it down. Counted
            // later, it could wrap the count around and make saturated()
            // true on an idle pool.
            outstanding_.fetch_add(1, std::memory_order_relaxed);
        }
        ready_.notify_one();
        return true;
    }

    [[nodiscard]] std::size_t thread_count() const noexcept { return workers_.size(); }

    /// How many tasks are waiting for a worker. A snapshot that may be stale
    /// by the time it is used; intended for load-shedding decisions.
    [[nodiscard]] std::size_t queued() const noexcept {
        return queued_.load(std::memory_order_relaxed);
    }

    /// Whether there are more tasks, queued or running, than workers: some
    /// task is waiting with no worker free to take it. A snapshot, like
    /// queued().
    ///
    /// Better than `queued() > 0` for load shedding: a task queued while a
    /// worker is idle is picked up within microseconds, so a momentarily
    /// non-empty queue says nothing about load.
    [[nodiscard]] bool saturated() const noexcept {
        return outstanding_.load(std::memory_order_relaxed) > workers_.size();
    }

private:
    void worker_loop(const std::stop_token& stop) noexcept;

    const std::size_t capacity_;
    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::deque<Job> queue_;
    std::atomic<std::size_t> queued_{0};      ///< queue_.size(), readable without the lock.
    std::atomic<std::size_t> outstanding_{0}; ///< Tasks queued or running.
    bool stopping_{false};

    // Declared last: the workers use the members above, so they must start
    // after those are initialized and be joined before those are destroyed.
    std::vector<std::jthread> workers_;
};

} // namespace http
