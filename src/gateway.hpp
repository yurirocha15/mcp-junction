#pragma once

#include "admission.hpp"
#include "config.hpp"
#include "metrics.hpp"

#include <mcp/core/async.hpp>
#include <mcp/core/executor.hpp>
#include <mcp/server/server.hpp>

#include <boost/asio/steady_timer.hpp>

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace junction {

class AdminServer;
class Logger;
class Upstream;
struct Catalog;

/// The texts a forwarded tool call fails with, each followed by detail.
inline constexpr std::string_view g_TEXT_UPSTREAM_ERROR = "upstream error";
inline constexpr std::string_view g_TEXT_UNAVAILABLE = "upstream unavailable";
inline constexpr std::string_view g_TEXT_TIMED_OUT = "upstream timed out";
inline constexpr std::string_view g_TEXT_BUSY = "upstream busy";
inline constexpr std::string_view g_TEXT_TOO_LARGE = "upstream result too large";
inline constexpr std::string_view g_TEXT_SHUTTING_DOWN = "shutting down";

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

    /// Ends run() as SIGTERM does; callable from any thread.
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

    mcp::Task<void> start(mcp::Executor executor);
    void begin_drain();
    mcp::Task<void> shutdown();
    void register_catalog(const std::shared_ptr<Upstream>& upstream, Catalog& catalog);
    void start_admin(const mcp::Executor& executor);

    mcp::Task<Forwarded> forward(std::shared_ptr<const Route> route, std::string_view method,
                                 nlohmann::json params);
    mcp::Task<nlohmann::json> forward_tool(std::shared_ptr<const Route> route,
                                           const nlohmann::json& arguments);
    mcp::Task<nlohmann::json> forward_prompt(std::shared_ptr<const Route> route, nlohmann::json params);
    mcp::Task<nlohmann::json> forward_resource(std::shared_ptr<const Route> route,
                                               nlohmann::json params);

    Config config_;
    std::shared_ptr<Logger> logger_;
    EnvLookup env_;
    std::unique_ptr<Metrics> metrics_;
    InFlightLimit global_limit_;
    std::vector<std::shared_ptr<Upstream>> upstreams_;
    /// Upstreams whose catalog is registered.
    std::vector<bool> registered_;
    std::unique_ptr<AdminServer> admin_;
    std::atomic<std::uint16_t> admin_port_{0};
    std::atomic<bool> started_{false};
    std::atomic<bool> draining_{false};
    std::atomic<std::uint64_t> next_call_id_{1};
    /// The pause between attempts to start the required upstreams. start() owns the timer, so it
    /// ends with the event loop; shutdown() only cancels it.
    std::weak_ptr<boost::asio::steady_timer> start_timer_;
    mutable std::mutex state_mutex_;
    mcp::Server server_;
};

}  // namespace junction
