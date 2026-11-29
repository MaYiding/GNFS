#pragma once

// The heartbeat thread of tests/test_gnfs_e2e_ladder.cpp. While
// Pipeline::run() is in progress, it prints one GNFS_E2E_HEARTBEAT line on
// stderr per interval, built from the latest progress event and log message
// that the callbacks stored. The class lives here, with an interval that the
// caller chooses, so that tests/test_ladder_diagnostics.cpp can start it,
// capture its lines, and stop it on every pull request instead of waiting for
// a nightly rung.

#include "ladder_diagnostics.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace gnfs::tests::support {

// The ladder prints one heartbeat line per minute, and the log summary that
// the line carries is cut to this many bytes at a character boundary.
inline constexpr std::chrono::seconds kLadderHeartbeatInterval{60};
inline constexpr size_t kHeartbeatLogBytes = 160;

// Prints one heartbeat line on stderr per interval between start() and
// stop(). The callbacks of the pipeline only store the latest stage, progress
// fraction, and log message under the mutex. The heartbeat thread copies that
// state, releases the mutex, and then prints, so a callback never waits for
// the output. stop() wakes the thread at once and joins it, and the destructor
// calls stop(), so the thread ends however the run ended.
class LadderHeartbeat final {
    using Clock = std::chrono::steady_clock;

public:
    // `interval` is the time before the first line and between two lines.
    explicit LadderHeartbeat(Clock::duration interval) : interval_(interval) {}

    LadderHeartbeat(const LadderHeartbeat&) = delete;
    LadderHeartbeat& operator=(const LadderHeartbeat&) = delete;

    ~LadderHeartbeat() {
        stop();
    }

    // Starts the clock and the thread. Call it once. A thread that cannot
    // start throws std::system_error, which the caller handles.
    void start() {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            start_ = Clock::now();
        }
        thread_ = std::thread([this] { loop(); });
    }

    // Stores the stage that the latest progress event announced and the
    // phase_progress value that came with it.
    void observe_progress(std::string_view stage, double progress) {
        const std::lock_guard<std::mutex> lock(mutex_);
        stage_.assign(stage);
        progress_ = progress;
    }

    // Stores the one-line summary of the latest log message. The timestamp of
    // the entry is left out, because elapsed= dates the heartbeat line.
    void observe_log(std::string_view message) {
        const std::lock_guard<std::mutex> lock(mutex_);
        last_log_ = heartbeat_log_summary(message, kHeartbeatLogBytes);
    }

    // The lines printed so far. The count stops changing once stop() returned.
    [[nodiscard]] unsigned long long lines_printed() const {
        return lines_.load();
    }

    // Stops the thread and joins it. A second call, or a call on a heartbeat
    // that never started, does nothing.
    void stop() {
        {
            // The flag changes under the mutex, so a stop that lands between
            // the check of the predicate and the wait still wakes the thread.
            const std::lock_guard<std::mutex> lock(mutex_);
            stop_.store(true);
        }
        condition_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void loop() noexcept {
        try {
            std::unique_lock<std::mutex> lock(mutex_);
            Clock::time_point next = Clock::now() + interval_;
            while (!condition_.wait_until(lock, next, [this] { return stop_.load(); })) {
                // Copies, because a callback may change the state as soon as
                // the mutex is released.
                const std::string stage = stage_;
                const std::string last_log = last_log_;
                const double progress = progress_;
                const auto elapsed =
                    std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start_);
                lock.unlock();
                print_line(static_cast<long long>(elapsed.count()), stage, progress, last_log);
                lock.lock();
                next = Clock::now() + interval_;
            }
        } catch (...) {
            // The heartbeat is diagnostic: losing it must not end the process.
        }
    }

    // One call, so the line never interleaves with another writer of stderr.
    void print_line(long long elapsed_seconds, const std::string& stage, double progress,
                    const std::string& last_log) {
        const std::string line = heartbeat_line(elapsed_seconds, stage, progress, last_log);
        std::fprintf(stderr, "%s\n", line.c_str());
        lines_.fetch_add(1);
    }

    const Clock::duration interval_;
    std::mutex mutex_;
    std::condition_variable condition_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<unsigned long long> lines_{0};
    Clock::time_point start_{};
    std::string stage_;
    double progress_ = -1.0;
    std::string last_log_;
};

} // namespace gnfs::tests::support
