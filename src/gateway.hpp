#pragma once

#include "admission.hpp"
#include "config.hpp"
#include "metrics.hpp"

#include <mcp/client/cancellation_token.hpp>
#include <mcp/core/async.hpp>
#include <mcp/core/context.hpp>
#include <mcp/core/executor.hpp>
#include <mcp/protocol/completion.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/tls.hpp>
#include <mcp/transport/transport.hpp>

#include <boost/asio/steady_timer.hpp>

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace junction {

class AdminServer;
class Logger;
class TokenTable;
class Upstream;
struct Catalog;

/// The texts a forwarded tool call fails with, each followed by detail.
inline constexpr std::string_view g_TEXT_UPSTREAM_ERROR = "upstream error";
inline constexpr std::string_view g_TEXT_UNAVAILABLE = "upstream unavailable";
inline constexpr std::string_view g_TEXT_TIMED_OUT = "upstream timed out";
inline constexpr std::string_view g_TEXT_BUSY = "upstream busy";
inline constexpr std::string_view g_TEXT_TOO_LARGE = "upstream result too large";
inline constexpr std::string_view g_TEXT_SHUTTING_DOWN = "shutting down";
inline constexpr std::string_view g_TEXT_CANCELLED = "cancelled";

/// The gateway: one MCP server whose tools, prompts and resources are those of its upstreams,
/// served over Streamable HTTP in every protocol revision the SDK serves.
class Gateway {
   public:
    Gateway(Config config, std::shared_ptr<Logger> logger, EnvLookup env = process_env);
    ~Gateway();

    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;

    /// Serves until SIGINT, SIGTERM or stop(), then shuts down: readiness drops, the calls in
    /// flight get `drain_timeout` to finish, the upstreams are closed, and the process's
    /// children have exited or been ended. Throws when the gateway cannot start.
    void run();

    /// Serves one client over standard input and output instead, until its input ends, SIGINT,
    /// SIGTERM or stop(), then shuts down as run() does. Nothing else may write to standard
    /// output meanwhile: it is pointed at standard error while the client is served.
    void run_stdio();

    /// Ends run() or run_stdio() as SIGTERM does; callable from any thread.
    void stop();

    /// The port of the MCP endpoint while run() serves, else 0.
    [[nodiscard]] std::uint16_t port() const;
    /// The port of the admin listener once it listens, else 0.
    [[nodiscard]] std::uint16_t admin_port() const { return admin_port_.load(); }

    /// Every required upstream is available and the gateway is not stopping.
    [[nodiscard]] bool ready() const;
    /// ready(), with each upstream's state.
    [[nodiscard]] nlohmann::json readiness() const;

    [[nodiscard]] Metrics& metrics() { return *metrics_; }
    [[nodiscard]] const Config& config() const { return config_; }

   private:
    struct Route;
    struct Forwarded;
    class WatchGuard;
    /// A call in flight upstream for a client request, and the token that cancels it.
    struct Watched {
        const mcp::Context* context;
        mcp::CancellationToken token;
    };

    mcp::Task<void> start(mcp::Executor executor);
    /// run_stdio()'s work on its event loop: start, serve the client, drain, shut down.
    mcp::Task<void> serve_stdio(std::shared_ptr<mcp::ITransport> transport, mcp::Executor executor);
    /// Begins the drain of run_stdio(): new calls are refused, and once the calls in flight have
    /// finished or `drain_timeout` passed, @p transport closes, which ends the client's session.
    void stop_stdio(std::shared_ptr<mcp::ITransport> transport, const mcp::Executor& executor);
    /// Waits until no call is in flight, for @p timeout at most.
    mcp::Task<void> wait_for_calls(std::chrono::milliseconds timeout);
    /// Closes the admin listener and the upstreams at once, for a loop that a deadline ended
    /// before shutdown() finished.
    void close_now();
    void begin_drain();
    mcp::Task<void> shutdown();
    void register_catalog(const std::shared_ptr<Upstream>& upstream, Catalog& catalog);
    void start_admin(const mcp::Executor& executor);

    /// Sends @p method to the route's upstream. A call made for a client request passes that
    /// request's @p context, so the client cancelling it cancels the upstream call.
    mcp::Task<Forwarded> forward(std::shared_ptr<const Route> route, Method method,
                                 nlohmann::json params, const mcp::Context* context);
    mcp::Task<nlohmann::json> forward_tool(std::shared_ptr<const Route> route,
                                           const mcp::Context& context,
                                           const nlohmann::json& arguments);
    mcp::Task<nlohmann::json> forward_prompt(std::shared_ptr<const Route> route,
                                             const mcp::Context& context, nlohmann::json params);
    mcp::Task<nlohmann::json> forward_resource(std::shared_ptr<const Route> route,
                                               const mcp::Context& context, nlohmann::json params);
    mcp::Task<mcp::CompleteResult> complete(const mcp::CompleteParams& params);

    /// Starts watching @p context while its call is upstream; see sweep_cancelled().
    void watch(std::uint64_t call_id, const mcp::Context* context, const mcp::CancellationToken& token);
    void unwatch(std::uint64_t call_id);
    /// Cancels, every few milliseconds, the upstream calls whose client request was cancelled,
    /// and ends when no call is watched.
    mcp::Task<void> sweep_cancelled();

    Config config_;
    std::shared_ptr<Logger> logger_;
    EnvLookup env_;
    std::unique_ptr<Metrics> metrics_;
    std::shared_ptr<const mcp::TlsServerContext> listen_tls_;
    std::unique_ptr<TokenTable> tokens_;
    InFlightLimit global_limit_;
    std::vector<std::shared_ptr<Upstream>> upstreams_;
    /// Upstreams whose catalog is registered.
    std::vector<bool> registered_;
    std::unique_ptr<AdminServer> admin_;
    std::atomic<std::uint16_t> admin_port_{0};
    std::atomic<bool> started_{false};
    std::atomic<bool> draining_{false};
    /// Set while run_stdio() serves: what stop() does then.
    std::function<void()> stdio_stop_;
    std::mutex stdio_mutex_;
    /// shutdown() has released the upstreams.
    std::atomic<bool> stopped_{false};
    std::atomic<std::uint64_t> next_call_id_{1};
    /// The pause between attempts to start the required upstreams. start() owns the timer, so it
    /// ends with the event loop; shutdown() only cancels it.
    std::weak_ptr<boost::asio::steady_timer> start_timer_;
    mutable std::mutex state_mutex_;
    /// The prompts each listed prompt name forwards to, for completion requests.
    std::unordered_map<std::string, std::shared_ptr<const Route>> prompt_routes_;
    std::optional<mcp::Executor> executor_;
    std::mutex watch_mutex_;
    std::unordered_map<std::uint64_t, Watched> watched_;
    bool sweeping_ = false;
    mcp::Server server_;
};

}  // namespace junction
