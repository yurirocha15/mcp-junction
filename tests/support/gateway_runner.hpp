#pragma once

#include "config.hpp"
#include "gateway.hpp"
#include "log.hpp"

#include <mcp/client/client.hpp>
#include <mcp/client/client_options.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace junction::test {

/// The path of the stdio fixture program.
const char* fixture_program();
/// A directory for the files a test writes, under the build tree.
std::string test_dir();

/// A configuration for a test: loopback ports chosen by the system, short restart pauses, and
/// @p upstreams as the "upstreams" object; @p overrides is merged over it.
nlohmann::json test_config(nlohmann::json upstreams,
                           const nlohmann::json& overrides = nlohmann::json::object());

/// A gateway run on a thread of its own, with its log lines kept.
class GatewayRunner {
   public:
    /// Starts the gateway; with @p wait_ready, waits until it is ready to serve.
    explicit GatewayRunner(const nlohmann::json& config, bool wait_ready = true,
                           EnvLookup env = process_env);
    ~GatewayRunner();

    GatewayRunner(const GatewayRunner&) = delete;
    GatewayRunner& operator=(const GatewayRunner&) = delete;

    [[nodiscard]] Gateway& gateway() { return *gateway_; }
    [[nodiscard]] std::string url() const;
    [[nodiscard]] std::uint16_t port() const { return gateway_->port(); }
    [[nodiscard]] std::uint16_t admin_port() const { return gateway_->admin_port(); }
    [[nodiscard]] std::vector<std::string> logs() const;
    /// Whether a log line holds @p text.
    [[nodiscard]] bool logged(const std::string& text) const;

    /// Waits until @p condition holds, for @p timeout at most; returns whether it held.
    static bool wait_for(const std::function<bool()>& condition,
                         std::chrono::milliseconds timeout = std::chrono::seconds(15));

    /// Stops the gateway and waits for run() to return.
    void stop();
    /// What run() threw, if it did.
    [[nodiscard]] std::exception_ptr error() const;

   private:
    std::shared_ptr<Redactor> redactor_;
    std::shared_ptr<Logger> logger_;
    std::unique_ptr<Gateway> gateway_;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::vector<std::string> lines_;
    std::exception_ptr error_;
    std::atomic<bool> finished_{false};
};

/// Options for a downstream client of protocol revision 2026-07-28 or of the revisions before.
mcp::ClientOptions client_options(bool modern);

/// A downstream client connected to @p url, running its own event loop.
std::unique_ptr<mcp::Client> connect_client(const std::string& url, bool modern);

/// How a downstream client reaches an HTTPS or authenticating gateway.
struct ClientSetup {
    /// The only authority the client trusts; empty trusts the system's.
    std::string ca_file;
    std::string certificate_file;
    std::string key_file;
    std::string bearer_token;
};

/// A downstream client connected to @p url with @p setup.
std::unique_ptr<mcp::Client> connect_client(const std::string& url, bool modern,
                                            const ClientSetup& setup);

/// The text of the first content item of @p result.
std::string first_text(const mcp::CallToolResult& result);

}  // namespace junction::test
