#include "circuit.hpp"

namespace junction {

CircuitBreaker::CircuitBreaker(std::size_t failure_threshold, std::chrono::milliseconds open_time,
                               Clock clock)
    : failure_threshold_(failure_threshold == 0 ? 1 : failure_threshold),
      open_time_(open_time),
      clock_(clock ? std::move(clock) : Clock([] { return std::chrono::steady_clock::now(); })) {}

void CircuitBreaker::record_success() {
    std::scoped_lock lock(mutex_);
    failures_ = 0;
    state_.store(State::eClosed, std::memory_order_release);
}

void CircuitBreaker::record_failure() {
    std::scoped_lock lock(mutex_);
    switch (state_.load(std::memory_order_acquire)) {
        case State::eClosed:
            if (++failures_ >= failure_threshold_) {
                open_locked();
            }
            break;
        case State::eHalfOpen:
            open_locked();
            break;
        case State::eOpen:
            break;
    }
}

bool CircuitBreaker::take_probe() {
    std::scoped_lock lock(mutex_);
    if (state_.load(std::memory_order_acquire) != State::eOpen || clock_() - opened_at_ < open_time_) {
        return false;
    }
    state_.store(State::eHalfOpen, std::memory_order_release);
    return true;
}

void CircuitBreaker::open_locked() {
    failures_ = 0;
    opened_at_ = clock_();
    state_.store(State::eOpen, std::memory_order_release);
}

}  // namespace junction
