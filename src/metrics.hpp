#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace junction {

/// The methods the gateway forwards.
enum class Method : std::uint8_t {
    eToolsCall,
    ePromptsGet,
    eResourcesRead,
    eCompletion
};
inline constexpr std::size_t g_METHOD_COUNT = 4;

/// How a forwarded call ended.
enum class Outcome : std::uint8_t {
    eOk,             ///< The upstream answered with a result.
    eUpstreamError,  ///< The upstream answered with an error.
    eUnavailable,    ///< The upstream could not be reached or its session ended.
    eTimeout,        ///< The upstream did not answer in time.
    eBusy,           ///< Refused before reaching the upstream: too many calls in flight.
    eTooLarge,       ///< The upstream's answer was larger than the gateway takes.
    eShuttingDown,   ///< Refused before reaching the upstream: the gateway is stopping.
    eCancelled,      ///< The client cancelled the call, and the gateway cancelled it upstream.
};
inline constexpr std::size_t g_OUTCOME_COUNT = 8;

/// Why the gateway refused or failed a call itself.
enum class Rejection : std::uint8_t {
    eBusy,
    eTooLarge,
    eShuttingDown
};
inline constexpr std::size_t g_REJECTION_COUNT = 3;

/// Upstream notifications the gateway does not pass on.
enum class DroppedKind : std::uint8_t {
    eLog,
    eResourceUpdated,
    eProgress
};
inline constexpr std::size_t g_DROPPED_COUNT = 3;

std::string_view method_label(Method method);
std::string_view outcome_label(Outcome outcome);

/// A Prometheus histogram of durations, in seconds.
class Histogram {
   public:
    static constexpr std::array<double, 15> g_BOUNDS{
        0.0005, 0.001, 0.0025, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1.0, 2.5, 5.0, 10.0, 30.0};

    void observe(std::chrono::nanoseconds duration);
    void render(std::string& out, std::string_view name, std::string_view labels) const;

   private:
    std::array<std::atomic<std::uint64_t>, g_BOUNDS.size() + 1> buckets_{};
    std::atomic<std::uint64_t> count_{0};
    std::atomic<std::uint64_t> sum_ns_{0};
};

/// What the gateway counts for one upstream.
struct UpstreamMetrics {
    std::array<std::array<std::atomic<std::uint64_t>, g_OUTCOME_COUNT>, g_METHOD_COUNT> calls{};
    /// From the handler's start to its end.
    Histogram total_seconds;
    /// The wait for the upstream's answer.
    Histogram upstream_seconds;
    std::atomic<int> up{0};
    std::atomic<std::uint64_t> catalog_items{0};
    std::atomic<std::uint64_t> catalog_excluded{0};
    std::atomic<std::uint64_t> catalog_trimmed{0};
    std::atomic<int> catalog_stale{0};
    std::atomic<std::uint64_t> restarts{0};

    void count(Method method, Outcome outcome) {
        calls[static_cast<std::size_t>(method)][static_cast<std::size_t>(outcome)].fetch_add(
            1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t calls_of(Method method, Outcome outcome) const {
        return calls[static_cast<std::size_t>(method)][static_cast<std::size_t>(outcome)].load(
            std::memory_order_relaxed);
    }
};

/// Every metric of the gateway. The label values come from the configuration or fixed sets,
/// never from what a client or an upstream sends.
class Metrics {
   public:
    explicit Metrics(const std::vector<std::string>& upstream_ids);

    /// The metrics of upstream @p id, which must be one of those the constructor was given.
    UpstreamMetrics& upstream(std::string_view id);

    void reject(Rejection reason) {
        rejected_[static_cast<std::size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
    }
    void drop(DroppedKind kind) {
        dropped_[static_cast<std::size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
    }
    void auth_failed() { auth_failures_.fetch_add(1, std::memory_order_relaxed); }
    /// Counts a configuration reload, applied or refused.
    void config_reloaded(bool applied) {
        reloads_[applied ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t config_reloads(bool applied) const {
        return reloads_[applied ? 0 : 1].load(std::memory_order_relaxed);
    }
    /// Counts a fetch of the OAuth issuer's keys, done or failed.
    void oauth_keys_fetched(bool done) {
        key_fetches_[done ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t oauth_key_fetches(bool done) const {
        return key_fetches_[done ? 0 : 1].load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t auth_failures() const {
        return auth_failures_.load(std::memory_order_relaxed);
    }
    void child_started() { stdio_children_.fetch_add(1, std::memory_order_relaxed); }
    void child_ended() { stdio_children_.fetch_sub(1, std::memory_order_relaxed); }

    [[nodiscard]] std::uint64_t rejected(Rejection reason) const {
        return rejected_[static_cast<std::size_t>(reason)].load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t dropped(DroppedKind kind) const {
        return dropped_[static_cast<std::size_t>(kind)].load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::int64_t stdio_children() const {
        return stdio_children_.load(std::memory_order_relaxed);
    }

    /// The Prometheus text exposition of every metric.
    [[nodiscard]] std::string render() const;

   private:
    std::map<std::string, std::unique_ptr<UpstreamMetrics>, std::less<>> upstreams_;
    std::array<std::atomic<std::uint64_t>, g_REJECTION_COUNT> rejected_{};
    std::array<std::atomic<std::uint64_t>, g_DROPPED_COUNT> dropped_{};
    std::atomic<std::int64_t> stdio_children_{0};
    std::atomic<std::uint64_t> auth_failures_{0};
    /// Reloads applied, then refused.
    std::array<std::atomic<std::uint64_t>, 2> reloads_{};
    /// Fetches of the OAuth issuer's keys done, then failed.
    std::array<std::atomic<std::uint64_t>, 2> key_fetches_{};
};

}  // namespace junction
