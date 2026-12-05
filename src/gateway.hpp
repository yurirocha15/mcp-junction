#pragma once

#include "admission.hpp"
#include "config.hpp"
#include "metrics.hpp"
#include "reload.hpp"
#include "tls.hpp"

#include <mcp/client/cancellation_token.hpp>
#include <mcp/core/async.hpp>
#include <mcp/core/context.hpp>
#include <mcp/core/executor.hpp>
#include <mcp/protocol/completion.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/tls.hpp>
#include <mcp/transport/transport.hpp>

#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcp {
class StreamableHttpSessionManager;
}  // namespace mcp

namespace junction {

class AdminServer;
class ClientTokenChecker;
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

    /// Makes run() and run_stdio() pass @p path to reload_file() on each SIGHUP. Call it before
    /// either; without it the gateway does not handle SIGHUP.
    void set_config_file(std::filesystem::path path);

    /// Applies @p next, as long as it changes only what a running gateway can take (see
    /// ConfigChanges::live): the log level, the client tokens, the in-flight limits, the call
    /// timeout and the memory budget they are checked against. A configuration that changes
    /// anything else is refused whole, and the gateway keeps the one it has. Calls in flight keep
    /// the limits and timeout they started with. Callable from any thread.
    ReloadResult reload(Config next);
    /// Reads @p path as load_config_file() does, then passes it to reload(). A file that cannot
    /// be read, or that does not parse or pass the checks, is refused.
    ReloadResult reload_file(const std::filesystem::path& path);

    /// The port of the MCP endpoint while run() serves, else 0.
    [[nodiscard]] std::uint16_t port() const;
    /// The port of the admin listener once it listens, else 0.
    [[nodiscard]] std::uint16_t admin_port() const { return admin_port_.load(); }

    /// Every required upstream is available and the gateway is not stopping.
    [[nodiscard]] bool ready() const;
    /// ready(), with each upstream's state.
    [[nodiscard]] nlohmann::json readiness() const;

    [[nodiscard]] Metrics& metrics() { return *metrics_; }
    /// The configuration the gateway started with; reload() leaves it as it is.
    [[nodiscard]] const Config& config() const { return config_; }

   private:
    struct Route;
    struct Forwarded;
    class WatchGuard;
    /// Answers a forwarded request that failed. An upstream that names the request's params as
    /// invalid has that code passed on, so the client learns its request is at fault; every other
    /// failure is an internal error.
    [[noreturn]] static void fail(const Forwarded& forwarded);
    /// Answers a read of @p uri, which no upstream has, as the SDK answers an unknown resource.
    [[noreturn]] static void resource_not_found(const mcp::Context& context, const std::string& uri,
                                                const std::string& text);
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
    /// The steps shutdown() and close_now() share: stops new calls and the waits that start
    /// work, closes the admin listener, and closes the upstreams, which it returns.
    std::vector<std::shared_ptr<Upstream>> close_services();
    void begin_drain();
    mcp::Task<void> shutdown();
    void register_catalog(const std::shared_ptr<Upstream>& upstream, Catalog& catalog);
    void start_admin(const mcp::Executor& executor);
    /// Reloads config_file_ on each SIGHUP until shutdown() or close_now() cancels the wait.
    mcp::Task<void> reload_on_hangup(mcp::Executor executor);
    void cancel_hangup_wait();
    /// Checks the listen.tls files every check interval, on @p strand, and serves them once they
    /// have changed and load; ends when stop_tls_reloads() cancels its wait.
    mcp::Task<void> check_listen_tls(boost::asio::any_io_executor strand);
    /// Serves @p context, which @p files built when they had @p stamps, to the connections
    /// accepted from now on. The caller holds reload_mutex_.
    void use_listen_tls(std::shared_ptr<const mcp::TlsServerContext> context, const ListenTls& files,
                        std::vector<FileStamp> stamps);
    /// Ends check_listen_tls() and lets reload() no longer reach the listener. Call it after
    /// setting draining_.
    void stop_tls_reloads();
    [[nodiscard]] std::shared_ptr<const TokenTable> tokens() const;

    /// Sends @p method to the route's upstream. A call made for a client request passes that
    /// request's @p context, so the client cancelling it cancels the upstream call, and the
    /// upstream's progress reaches a client that asked for progress.
    mcp::Task<Forwarded> forward(std::shared_ptr<const Route> route, Method method,
                                 nlohmann::json params, mcp::Context* context);
    mcp::Task<nlohmann::json> forward_tool(std::shared_ptr<const Route> route, mcp::Context& context,
                                           const nlohmann::json& arguments);
    mcp::Task<nlohmann::json> forward_prompt(std::shared_ptr<const Route> route, mcp::Context& context,
                                             nlohmann::json params);
    mcp::Task<nlohmann::json> forward_resource(std::shared_ptr<const Route> route,
                                               mcp::Context& context);
    /// The route of a read of the URI in @p params, which a client expanded from the template of
    /// @p route; null when the URI does not name a resource of the template's upstream.
    static std::shared_ptr<const Route> template_read_route(const Route& route,
                                                            const nlohmann::json& params);
    /// Reads the resource whose URI a client expanded from the template of @p route.
    mcp::Task<nlohmann::json> forward_template_read(std::shared_ptr<const Route> route,
                                                    mcp::Context& context, nlohmann::json params);
    mcp::Task<mcp::CompleteResult> complete(const mcp::CompleteParams& params);

    /// An upstream resource a client subscribes to.
    struct SubscriptionTarget {
        std::shared_ptr<Upstream> upstream;
        std::string original;  ///< The upstream's URI for it.
    };
    /// The target of a subscription to the listed @p uri. Throws the error the client gets:
    /// @p not_found for a URI no started upstream serves, invalid params when its upstream does
    /// not send updates.
    SubscriptionTarget subscription_target(const std::string& uri, int not_found) const;
    /// resources/subscribe of a client of revision 2025-11-25 or earlier: the session holds one
    /// subscription of the upstream to the resource until it unsubscribes or ends.
    void subscribe_resource(const mcp::Context& context, const std::string& uri);
    /// resources/unsubscribe: ends the subscription the session holds, when it holds one.
    void unsubscribe_resource(const mcp::Context& context, const std::string& uri);
    /// The session @p session_key ended: the subscriptions it held end with it.
    void session_ended(std::uint64_t session_key);
    /// A 2026-07-28 subscriptions/listen stream opened or closed: the upstreams are subscribed
    /// to its resources while it is open.
    void listen_changed(const mcp::ListenEvent& event);
    /// Passes an update of @p upstream's resource @p uri on to the subscribed clients.
    void resource_updated(const std::string& upstream, const std::string& uri);
    mcp::Task<void> send_update(std::shared_ptr<const std::string> uri);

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
    /// The stamps of the files of running_.listen_tls when listen_tls_ was built from them, or
    /// when they were last tried; guarded by reload_mutex_.
    std::vector<FileStamp> listen_tls_stamps_;
    /// The client endpoint's TLS context; guarded by reload_mutex_.
    std::shared_ptr<const mcp::TlsServerContext> listen_tls_;
    /// The client tokens; null when clients are not authenticated. Guarded by tokens_mutex_.
    std::shared_ptr<const TokenTable> tokens_;
    mutable std::mutex tokens_mutex_;
    /// Checks OAuth access tokens; set when the listener starts with auth.oauth.
    std::shared_ptr<ClientTokenChecker> oauth_;
    InFlightLimit global_limit_;
    std::atomic<std::chrono::milliseconds::rep> call_timeout_ms_;
    std::optional<std::filesystem::path> config_file_;
    /// Serializes reloads, and guards running_. Taken before state_mutex_ when both are held.
    std::mutex reload_mutex_;
    /// config_ with the values of the reloads applied.
    Config running_;
    /// The SIGHUP wait of reload_on_hangup(), which owns it; guarded by state_mutex_.
    std::weak_ptr<boost::asio::signal_set> hangup_signals_;
    /// The wait of check_listen_tls(), which owns it; guarded by state_mutex_.
    std::weak_ptr<boost::asio::steady_timer> tls_check_timer_;
    /// The listener while it serves TLS and the gateway does not drain, for set_tls(); guarded
    /// by state_mutex_.
    mcp::StreamableHttpSessionManager* tls_listener_ = nullptr;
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
    /// The template each listed resource template forwards to, for completion requests.
    std::unordered_map<std::string, std::shared_ptr<const Route>> template_routes_;
    std::optional<mcp::Executor> executor_;
    std::mutex watch_mutex_;
    std::unordered_map<std::uint64_t, Watched> watched_;
    bool sweeping_ = false;
    std::mutex subscriptions_mutex_;
    /// The listed resources each session of revision 2025-11-25 or earlier subscribed to; each
    /// holds one subscription of its upstream.
    std::unordered_map<std::uint64_t, std::map<std::string, SubscriptionTarget>> subscribed_;
    /// The resources each open subscriptions/listen stream holds a subscription to.
    std::unordered_map<std::uint64_t, std::vector<SubscriptionTarget>> listened_;
    mcp::Server server_;
};

}  // namespace junction
