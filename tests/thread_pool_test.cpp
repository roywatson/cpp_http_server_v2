#include "http/thread_pool.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <latch>
#include <memory>
#include <stop_token>
#include <thread>

using http::Job;
using http::ThreadPool;

using namespace std::chrono_literals;

// Several tests block workers on purpose. If the pool misbehaves they hang
// rather than fail; the ctest TIMEOUT property turns a hang into a failure.

TEST_CASE("Job wraps move-only callables with or without a stop token", "[thread_pool]") {
    int calls = 0;

    Job with_token{
        [owned = std::make_unique<int>(1), &calls](const std::stop_token&) { calls += *owned; }};
    Job without_token{[owned = std::make_unique<int>(10), &calls] { calls += *owned; }};

    REQUIRE(with_token);
    with_token(std::stop_token{});
    without_token(std::stop_token{});
    CHECK(calls == 11);

    const Job empty;
    CHECK_FALSE(empty);
}

TEST_CASE("ThreadPool runs every submitted task", "[thread_pool]") {
    constexpr int task_count = 500;
    std::atomic<int> runs{0};
    std::latch done{task_count};

    ThreadPool pool{4, task_count};
    for (int i = 0; i < task_count; ++i) {
        REQUIRE(pool.try_submit([&] {
            runs.fetch_add(1);
            done.count_down();
        }));
    }
    done.wait();

    CHECK(runs.load() == task_count);
}

TEST_CASE("ThreadPool runs tasks on all its threads at once", "[thread_pool]") {
    constexpr int threads = 4;
    // Each task waits for all the others to start, so this only completes if
    // all four run concurrently. The latches are declared before the pool so
    // that they outlive its workers.
    std::latch all_running{threads};
    std::latch done{threads};
    ThreadPool pool{threads, 16};
    REQUIRE(pool.thread_count() == threads);
    for (int i = 0; i < threads; ++i) {
        REQUIRE(pool.try_submit([&] {
            all_running.arrive_and_wait();
            done.count_down();
        }));
    }
    done.wait();
}

TEST_CASE("ThreadPool::try_submit refuses work when the queue is full", "[thread_pool]") {
    // Anything the tasks use is declared before the pool, so it outlives the
    // pool's destructor, which joins the workers.
    std::latch worker_busy{1};
    std::latch release{1};
    ThreadPool pool{1, 2};

    REQUIRE(pool.try_submit([&] {
        worker_busy.count_down();
        release.wait();
    }));
    worker_busy.wait(); // The only worker is now occupied, so the queue fills.

    CHECK(pool.try_submit([] {}));
    CHECK(pool.try_submit([] {}));

    SECTION("a refused task is not moved from") {
        struct OwningTask {
            std::unique_ptr<int> owned;

            void operator()() const {}
        };

        OwningTask task{.owned = std::make_unique<int>(42)};
        const bool accepted = pool.try_submit(std::move(task));
        CHECK_FALSE(accepted);
        // NOLINTNEXTLINE(bugprone-use-after-move): try_submit only moves on success
        CHECK(task.owned != nullptr);
    }

    release.count_down();
}

TEST_CASE("ThreadPool::saturated reports work waiting with no free worker", "[thread_pool]") {
    std::latch first_running{1};
    std::latch release_first{1};
    std::latch second_done{1};
    ThreadPool pool{1, 4};
    CHECK_FALSE(pool.saturated());

    REQUIRE(pool.try_submit([&] {
        first_running.count_down();
        release_first.wait();
    }));
    first_running.wait();
    CHECK_FALSE(pool.saturated()); // Busy, but nothing is waiting.

    REQUIRE(pool.try_submit([&] { second_done.count_down(); }));
    CHECK(pool.saturated()); // The second task has no worker to run it.

    release_first.count_down();
    second_done.wait();
    // The counter drops just after the task returns, so allow a moment.
    for (int i = 0; i < 1000 && pool.saturated(); ++i) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK_FALSE(pool.saturated());
}

TEST_CASE("ThreadPool::saturated stays false while tasks run one at a time", "[thread_pool]") {
    // One task at a time never needs more than one worker. A task that
    // finished before try_submit() counted it once wrapped the count of
    // outstanding tasks around, and saturated() flickered true on an idle
    // pool, shedding keep-alive for nothing.
    ThreadPool pool{4, 8};
    std::atomic<bool> done{false};
    std::atomic<bool> saw_saturated{false};
    {
        const std::jthread watcher{[&](const std::stop_token& stop) {
            while (!stop.stop_requested()) {
                if (pool.saturated()) {
                    saw_saturated = true;
                }
            }
        }};
        for (int i = 0; i < 100'000 && !saw_saturated; ++i) {
            done = false;
            REQUIRE(pool.try_submit([&] { done = true; }));
            while (!done) {
                std::this_thread::yield();
            }
        }
    }
    CHECK_FALSE(saw_saturated);
}

TEST_CASE("ThreadPool runs queued tasks before shutting down", "[thread_pool]") {
    std::atomic<int> runs{0};
    {
        std::latch release{1}; // Declared first, so it outlives the pool's workers.
        ThreadPool pool{1, 16};
        REQUIRE(pool.try_submit([&] { release.wait(); }));
        for (int i = 0; i < 5; ++i) {
            REQUIRE(pool.try_submit([&] { runs.fetch_add(1); }));
        }
        release.count_down();
        // The destructor runs here, possibly with tasks still queued.
    }
    CHECK(runs.load() == 5);
}

TEST_CASE("ThreadPool requests stop on running tasks when destroyed", "[thread_pool]") {
    std::atomic<bool> saw_stop{false};
    {
        std::latch started{1}; // Declared first, so it outlives the pool's workers.
        ThreadPool pool{1, 1};
        REQUIRE(pool.try_submit([&](const std::stop_token& stop) {
            started.count_down();
            while (!stop.stop_requested()) {
                std::this_thread::sleep_for(1ms);
            }
            saw_stop.store(true);
        }));
        started.wait();
    }
    CHECK(saw_stop.load());
}
