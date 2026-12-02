#pragma once

#include <mcp/server/server.hpp>
#include <mcp/transport/http_session_manager.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace junction::test {

/// What an upstream fixture serves.
struct FixtureOptions {
    /// Serve protocol revision 2026-07-28.
    bool modern = true;
    /// Serve the revisions before it, with initialize and sessions.
    bool legacy = true;
    /// Extra tools `t0`, `t1`, ... beside the fixture's own.
    std::size_t extra_tools = 0;
    /// List prompts and resources.
    bool prompts_and_resources = true;
    /// Complete the `name` argument of the `greet` prompt; applies with prompts_and_resources.
    bool completions = true;
    /// Declare resource subscriptions and count them in FixtureState; applies with
    /// prompts_and_resources.
    bool subscriptions = true;
    /// A file that gets one line per execution of the `count` tool; empty keeps the count in
    /// memory only.
    std::string count_file;
    /// The loopback port an HttpFixture listens on; 0 lets the system choose.
    std::uint16_t port = 0;
    /// Serve HTTPS with this certificate and key; empty serves plain HTTP.
    std::string tls_certificate;
    std::string tls_key;
    /// With TLS, require a client certificate from this authority.
    std::string tls_client_ca;
    /// Refuse requests that do not carry this bearer token; empty accepts every request.
    std::string bearer_token;
    /// Serve protected resource metadata that names this authorization server; needs `port` and
    /// `bearer_token`.
    std::string authorization_server;
};

/// What an in-process fixture saw.
struct FixtureState {
    std::atomic<std::uint64_t> counted{0};
    std::atomic<std::uint64_t> echoes{0};
    std::atomic<std::uint64_t> slow_started{0};
    /// `slow` calls that saw their cancellation and ended early.
    std::atomic<std::uint64_t> slow_cancelled{0};
    std::atomic<std::uint64_t> completions{0};
    std::atomic<std::uint64_t> annotated{0};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> progress_calls{0};
    /// `progress` calls whose request carried a progress token.
    std::atomic<std::uint64_t> progress_tokens{0};
    /// resources/subscribe and resources/unsubscribe requests.
    std::atomic<std::uint64_t> subscribed{0};
    std::atomic<std::uint64_t> unsubscribed{0};
    /// subscriptions/listen streams with resources that opened, and that closed.
    std::atomic<std::uint64_t> streams_opened{0};
    std::atomic<std::uint64_t> streams_closed{0};
};

/// Registers the fixture's tools, prompts and resources on @p server:
/// - tools `echo` {text}, `blob` {bytes}, `slow` {ms}, `count`, `env`, `crash`, `ask` {kind},
///   `log`, `sentinel`, `structured`, `annotated` {region, text} (with an `x-mcp-header`
///   annotation on `region`), `notify_changed`, `touch` {uri} (reports the resource as updated),
///   `say_env` {name}, `progress` {steps}, and `t0`... when asked;
/// - prompts `greet` {name} and `broken`, and completions for `greet`'s `name` argument;
/// - resources `fixture://doc/readme`, `fixture://doc/parts`, `fixture://doc/gone` (whose read
///   answers that it does not exist) and `fixture://doc/broken`, and the template
///   `fixture://item/{id}`, with completions for `id`.
void add_fixture_features(mcp::Server& server, std::shared_ptr<FixtureState> state,
                          const FixtureOptions& options);

/// A fixture served over Streamable HTTP on a loopback port, on a thread of its own.
class HttpFixture {
   public:
    explicit HttpFixture(FixtureOptions options = {});
    ~HttpFixture();

    HttpFixture(const HttpFixture&) = delete;
    HttpFixture& operator=(const HttpFixture&) = delete;

    [[nodiscard]] std::uint16_t port() const { return port_; }
    [[nodiscard]] std::string url() const {
        return std::string(tls_ ? "https" : "http") + "://127.0.0.1:" + std::to_string(port_) + "/mcp";
    }
    [[nodiscard]] FixtureState& state() { return *state_; }
    /// Legacy sessions open on the fixture.
    [[nodiscard]] std::size_t session_count() const;
    /// 2026-07-28 requests the fixture refused for headers that did not mirror their arguments.
    [[nodiscard]] std::uint64_t header_mismatch_rejections() const;

    void stop();

   private:
    std::shared_ptr<FixtureState> state_;
    std::unique_ptr<mcp::Server> server_;
    std::atomic<mcp::StreamableHttpSessionManager*> manager_{nullptr};
    std::thread thread_;
    std::uint16_t port_ = 0;
    bool tls_ = false;
};

}  // namespace junction::test
