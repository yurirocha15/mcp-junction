#pragma once

#include <atomic>
#include <cstddef>
#include <optional>

namespace junction {

/// A count of calls in flight with a ceiling: a call past it is refused, never queued. The ceiling
/// may change while calls are in flight; a lower one refuses new calls until enough have ended.
class InFlightLimit {
   public:
    explicit InFlightLimit(std::size_t limit) : limit_(limit) {}

    InFlightLimit(const InFlightLimit&) = delete;
    InFlightLimit& operator=(const InFlightLimit&) = delete;

    /// Counts one more call unless the limit is reached; returns whether it did.
    bool try_acquire() {
        auto current = count_.load(std::memory_order_relaxed);
        while (current < limit_.load(std::memory_order_relaxed)) {
            if (count_.compare_exchange_weak(current, current + 1, std::memory_order_acq_rel)) {
                return true;
            }
        }
        return false;
    }

    void release() { count_.fetch_sub(1, std::memory_order_acq_rel); }

    [[nodiscard]] std::size_t in_flight() const { return count_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t limit() const { return limit_.load(std::memory_order_relaxed); }
    void set_limit(std::size_t limit) { limit_.store(limit, std::memory_order_relaxed); }

   private:
    std::atomic<std::size_t> count_{0};
    std::atomic<std::size_t> limit_;
};

/// One admitted call: holds a place in the gateway's limit and in its upstream's until it ends.
class Permit {
   public:
    Permit(InFlightLimit& global, InFlightLimit& upstream) : global_(&global), upstream_(&upstream) {}
    ~Permit() { reset(); }

    Permit(Permit&& other) noexcept : global_(other.global_), upstream_(other.upstream_) {
        other.global_ = nullptr;
        other.upstream_ = nullptr;
    }
    Permit& operator=(Permit&& other) noexcept {
        if (this != &other) {
            reset();
            global_ = other.global_;
            upstream_ = other.upstream_;
            other.global_ = nullptr;
            other.upstream_ = nullptr;
        }
        return *this;
    }
    Permit(const Permit&) = delete;
    Permit& operator=(const Permit&) = delete;

   private:
    void reset() {
        if (global_ != nullptr) {
            global_->release();
            global_ = nullptr;
        }
        if (upstream_ != nullptr) {
            upstream_->release();
            upstream_ = nullptr;
        }
    }

    InFlightLimit* global_;
    InFlightLimit* upstream_;
};

/// Which limit refused a call.
enum class Refusal {
    eNone,
    eUpstream,
    eGlobal
};

/// Takes a place in both limits, or in neither: @p refused says which one was full.
std::optional<Permit> admit(InFlightLimit& global, InFlightLimit& upstream, Refusal* refused = nullptr);

}  // namespace junction
