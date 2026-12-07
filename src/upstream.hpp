#pragma once

#include "admission.hpp"
#include "catalog.hpp"
#include "circuit.hpp"
#include "config.hpp"

#include <mcp/client/client.hpp>
#include <mcp/client/subscription.hpp>
#include <mcp/core/async.hpp>
#include <mcp/core/executor.hpp>
#include <mcp/transport/tls.hpp>

#include <boost/asio/steady_timer.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mcp::auth {
class TokenStore;
}  // namespace mcp::auth

namespace junction {

class Logger;
class Metrics;
struct UpstreamMetrics;

/// The most resource URIs whose updates one upstream is asked for at once.
inline constexpr std::size_t g_MAX_SUBSCRIBED_URIS = 4096;

/// The wait before the @p attempt-th start again (counted from 0): @p initial doubled per
/// attempt up to @p max, then moved by up to a fifth either way by @p jitter, a value in [0, 1).
std::chrono::milliseconds restart_backoff(std::size_t attempt, std::chrono::milliseconds initial,
                                          std::chrono::milliseconds max, double jitter);

/// The variables a launched upstream gets: the gateway's `PATH`, `HOME`, `LANG` and `TZ`, when
/// set, then the upstream's own `env`, which wins.
std::map<std::string, std::string> child_environment(const UpstreamConfig& config,
                                                     const EnvLookup& env);

/// One upstream MCP server and the gateway's sessions with it.
///
/// The first session opens at start, and another, up to `clients`, once a call finds every open
/// one with a call in flight. Calls go to an open session without one, taking them in turn. A
/// launched server that ends is started again by the SDK within `max_restarts`; past that the
/// session is rebuilt after a growing pause. An HTTP upstream that stops answering trips the
/// circuit breaker, which a list request probes.
class Upstream : public std::enable_shared_from_this<Upstream> {
   public:
    /// What the gateway does when an upstream reports a changed list.
    using StaleHandler = std::function<void()>;
    /// What the gateway does with an update of a subscribed resource; @p uri is the upstream's own.
    using UpdateHandler = std::function<void(const std::string& uri)>;

    Upstream(UpstreamConfig config, const Config& global, const mcp::Executor& executor, Logger& logger,
             Metrics& metrics, EnvLookup env = process_env);
    ~Upstream();

    Upstream(const Upstream&) = delete;
    Upstream& operator=(const Upstream&) = delete;

    [[nodiscard]] const std::string& id() const { return config_.id; }
    [[nodiscard]] const UpstreamConfig& config() const { return config_; }
    [[nodiscard]] InFlightLimit& limit() { return limit_; }
    [[nodiscard]] UpstreamMetrics& metrics() { return *upstream_metrics_; }

    /// Connects the first session and reads the catalog through it. Returns the catalog; throws
    /// when the session cannot connect or a list breaks a limit. The other sessions open as calls
    /// need them, and each reads the catalog too, so every session has seen the tool list it
    /// calls with.
    mcp::Task<Catalog> start();

    /// Sends @p method to the next session that is up, and returns the result. Throws McpError
    /// as Client::send_request() does, with mcp::constants::jsonrpc::g_CONNECTION_CLOSED when no
    /// session is up.
    mcp::Task<nlohmann::json> request(std::string_view method, nlohmann::json params,
                                      const mcp::RequestOptions& options = {});

    /// Whether the upstream declared the completions capability when it last connected.
    [[nodiscard]] bool completes() const { return completes_.load(std::memory_order_relaxed); }
    /// Whether the upstream declared resource subscriptions when its first session last connected.
    [[nodiscard]] bool subscribes() const { return subscribes_.load(std::memory_order_relaxed); }

    /// Sets where the updates of subscribed resources go; call it before start().
    void on_resource_updated(UpdateHandler handler) { on_updated_ = std::move(handler); }

    /// Counts one more client subscription to the upstream's resource @p uri; for the first, the
    /// upstream is asked for the resource's updates. Returns false, and counts nothing, when
    /// @p uri is not subscribed yet and g_MAX_SUBSCRIBED_URIS are.
    bool subscribe(const std::string& uri);
    /// Counts one client subscription to @p uri less; with none left, the upstream is asked to
    /// stop the resource's updates.
    void unsubscribe(const std::string& uri);
    /// Whether a session with the upstream may be of revision 2026-07-28, whose questions come
    /// back in the answers to the client's requests.
    [[nodiscard]] bool asks_in_results() const { return config_.protocol != UpstreamProtocol::eLegacy; }

    /// Whether calls go to the upstream: a session is up and the circuit is closed.
    [[nodiscard]] bool available() const;

    /// Records how a call ended, for the circuit breaker: @p reached is false when the
    /// upstream could not be reached or did not answer in time.
    void record_call(bool reached);

    /// Starts watching the sessions: rebuilding those that ended and probing an open circuit.
    void supervise();

    /// Stops the watching and closes every session; launched servers are asked to exit.
    void close();

    /// Drops the sessions, so their clients are destroyed while the event loop still runs.
    void release();

    /// Launched server processes of this upstream that are running.
    [[nodiscard]] std::int64_t running_children() const { return running_children_.load(); }

   private:
    struct Session;
    /// The session a call goes to, and its client.
    struct Picked {
        std::shared_ptr<Session> session;
        std::shared_ptr<mcp::Client> client;
    };

    std::shared_ptr<mcp::Client> make_client(const std::shared_ptr<Session>& session);
    mcp::Task<Catalog> open_session(std::shared_ptr<Session> session, bool count_exclusions);
    /// Starts opening the next session, unless one is opening, all are open, or the pause after
    /// a failed opening has not passed.
    void open_another();
    /// Opens @p session; it takes calls once it has read the catalog. A catalog with other entries
    /// than the first session's marks the upstream's catalog stale.
    mcp::Task<void> open_more(std::shared_ptr<Session> session);
    /// The open session without a call in flight that comes next in turn; with none, the next
    /// one in turn, and another session starts opening.
    Picked pick();
    void on_process_exit(const std::shared_ptr<Session>& session, std::uint64_t generation,
                         bool requested);
    void schedule_rebuild(std::shared_ptr<Session> session);
    mcp::Task<void> rebuild(std::shared_ptr<Session> session);
    mcp::Task<void> watch_circuit();
    void update_up();

    /// Starts sync_subscriptions(), unless it runs: it reads subscribed_ again before it ends.
    /// The coroutines below take @p self so that the upstream outlives them.
    void request_sync();
    /// Brings what the first session's client is subscribed to in line with subscribed_: one
    /// resources/subscribe per URI in a session of revision 2025-11-25 or earlier, one
    /// subscriptions/listen stream for every URI in a 2026-07-28 session.
    mcp::Task<void> sync_subscriptions(std::shared_ptr<Upstream> self);
    /// Waits for the end of the subscriptions/listen @p stream; one that ends of itself is opened
    /// again after a pause.
    mcp::Task<void> watch_stream(std::shared_ptr<Upstream> self, mcp::Subscription stream,
                                 std::uint64_t serial);
    /// Syncs again after a growing pause, for a request the session could not take or a stream
    /// that ended.
    void retry_subscriptions();
    /// Passes on an update of @p params when its resource is subscribed; counts it as dropped when not.
    void resource_updated(const nlohmann::json& params);

    UpstreamConfig config_;
    const Config& global_;
    mcp::Executor executor_;
    Logger& logger_;
    Metrics& metrics_;
    UpstreamMetrics* upstream_metrics_;
    EnvLookup env_;
    /// The TLS context of an https:// upstream with its own settings; null for the defaults.
    std::shared_ptr<const mcp::TlsClientContext> tls_;
    /// The OAuth tokens the sessions share; null without OAuth.
    std::shared_ptr<mcp::auth::TokenStore> tokens_;
    InFlightLimit limit_;
    CircuitBreaker circuit_;
    std::vector<std::shared_ptr<Session>> sessions_;
    /// Sessions that have opened: calls go to sessions_[0] to sessions_[opened_ - 1].
    std::atomic<std::size_t> opened_{0};
    /// sessions_[opened_] is opening.
    std::atomic<bool> opening_{false};
    /// Openings that failed since the last one that succeeded; written by the opening only.
    std::size_t open_failures_ = 0;
    /// The steady clock time, in its ticks, before which no session starts opening.
    std::atomic<std::chrono::steady_clock::rep> next_open_{0};
    std::atomic<std::size_t> next_{0};
    std::atomic<bool> closing_{false};
    std::atomic<std::int64_t> running_children_{0};
    std::atomic<bool> completes_{false};
    std::atomic<bool> subscribes_{false};
    /// The first session is of revision 2026-07-28.
    std::atomic<bool> modern_{false};
    /// The fingerprint of the catalog read at start, to tell a changed catalog after a rebuild.
    std::vector<std::string> fingerprint_;
    std::mutex fingerprint_mutex_;
    std::shared_ptr<boost::asio::steady_timer> circuit_timer_;

    UpdateHandler on_updated_;
    /// Guards the members below it.
    std::mutex subscriptions_mutex_;
    /// Client subscriptions per upstream resource URI; a URI leaves with its last one.
    std::map<std::string, std::size_t, std::less<>> subscribed_;
    /// The URIs the client of applied_client_ is subscribed to.
    std::set<std::string> applied_;
    std::weak_ptr<mcp::Client> applied_client_;
    /// The open subscriptions/listen stream of a 2026-07-28 session, and its number.
    std::optional<mcp::Subscription> stream_;
    std::uint64_t stream_serial_ = 0;
    /// After the next sync, every subscribed resource is reported as updated: the server
    /// restarted, so updates may have been missed.
    bool announce_ = false;
    bool syncing_ = false;
    std::size_t retry_attempt_ = 0;
    std::shared_ptr<boost::asio::steady_timer> retry_timer_;
};

}  // namespace junction
