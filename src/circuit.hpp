#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>

namespace junction {

/// Stops calls to an upstream that keeps failing to answer, and lets one probe through after a
/// pause to find out whether it is back.
///
/// Closed: calls go through; `failure_threshold` failures in a row open it. Open: calls are
/// refused at once; once `open_time` has passed, take_probe() hands out one probe and the
/// circuit is half-open. Half-open: calls are still refused; the probe's success closes the
/// circuit and its failure opens it again for another `open_time`.
class CircuitBreaker {
   public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    enum class State {
        eClosed,
        eOpen,
        eHalfOpen
    };

    CircuitBreaker(std::size_t failure_threshold, std::chrono::milliseconds open_time,
                   Clock clock = {});

    /// Whether a call may go to the upstream now.
    [[nodiscard]] bool allows_calls() const {
        return state_.load(std::memory_order_acquire) == State::eClosed;
    }

    /// The upstream answered: the failure count starts again, and a half-open circuit closes.
    void record_success();

    /// The upstream did not answer.
    void record_failure();

    /// True once per pause: the caller sends the probe and reports its outcome.
    bool take_probe();

    [[nodiscard]] State state() const { return state_.load(std::memory_order_acquire); }

   private:
    void open_locked();

    std::size_t failure_threshold_;
    std::chrono::milliseconds open_time_;
    Clock clock_;
    std::atomic<State> state_{State::eClosed};
    std::mutex mutex_;
    std::size_t failures_ = 0;
    std::chrono::steady_clock::time_point opened_at_{};
};

}  // namespace junction
