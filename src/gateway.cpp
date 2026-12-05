#include "gateway.hpp"

#include "admin.hpp"
#include "auth.hpp"
#include "catalog.hpp"
#include "client_oauth.hpp"
#include "input_bridge.hpp"
#include "log.hpp"
#include "progress_relay.hpp"
#include "sanitize.hpp"
#include "tls.hpp"
#include "upstream.hpp"
#include "uri_codec.hpp"

#include <junction/version.hpp>

#include <mcp/client/error.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/server/http_run_options.hpp>
#include <mcp/server/mrtr_options.hpp>
#include <mcp/server/request_error.hpp>
#include <mcp/transport/http_session_manager.hpp>
#include <mcp/transport/stdio.hpp>
#include <mcp/transport/transport.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <csignal>
#include <exception>
#include <string_view>
#include <thread>

namespace junction {

namespace {

constexpr std::size_t g_MAX_DETAIL_CHARS = 1000;
/// How often a shutdown looks whether the calls in flight, or the launched servers, have ended.
constexpr std::chrono::milliseconds g_SHUTDOWN_POLL{10};
/// How often the calls in flight are checked for a client's cancellation.
constexpr std::chrono::milliseconds g_CANCEL_SWEEP{25};
/// The events a client session of revision 2025-11-25 or earlier keeps for resuming its streams.
constexpr std::size_t g_RESUMABLE_EVENTS = 16;
/// The bytes those events may hold; the newest event is kept whatever its size.
constexpr std::size_t g_RESUMABLE_BYTES = std::size_t{1} << 20;

std::vector<std::string> upstream_ids(const Config& config) {
    std::vector<std::string> ids;
    ids.reserve(config.upstreams.size());
    for (const auto& upstream : config.upstreams) {
        ids.push_back(upstream.id);
    }
    return ids;
}

mcp::Implementation server_info() {
    mcp::Implementation info;
    info.name = "mcp-junction";
    info.version = g_VERSION;
    return info;
}

/// Every kind is declared, so a client finds the lists even when no upstream fills one.
mcp::ServerCapabilities server_capabilities() {
    mcp::ServerCapabilities capabilities;
    capabilities.tools = mcp::ServerCapabilities::ToolsCapability{};
    capabilities.prompts = mcp::ServerCapabilities::PromptsCapability{};
    capabilities.resources = mcp::ServerCapabilities::ResourcesCapability{};
    capabilities.resources->subscribe = true;
    capabilities.completions = nlohmann::json::object();
    return capabilities;
}

/// Whether @p error carries a transport failure for a message over the size limit.
bool is_message_too_large(const mcp::McpError& error) {
    try {
        std::rethrow_if_nested(error);
    } catch (const mcp::TransportError& nested) {
        return nested.kind() == mcp::TransportError::Kind::eProtocol;
    } catch (...) {
    }
    return false;
}

Outcome classify(const mcp::McpError& error) {
    if (error.code() == mcp::constants::jsonrpc::g_REQUEST_TIMEOUT) {
        return Outcome::eTimeout;
    }
    if (error.code() == mcp::constants::jsonrpc::g_CONNECTION_CLOSED) {
        return is_message_too_large(error) ? Outcome::eTooLarge : Outcome::eUnavailable;
    }
    return Outcome::eUpstreamError;
}

nlohmann::json tool_error(const std::string& text) {
    nlohmann::json content = nlohmann::json::array();
    content.push_back({{"type", "text"}, {"text", text}});
    return {{"content", std::move(content)}, {"isError", true}};
}

bool is_failure(Outcome outcome) { return outcome != Outcome::eOk; }

mcp::CompleteResult no_completions() { return {}; }

}  // namespace

/// What a registered handler forwards to.
struct Gateway::Route {
    std::shared_ptr<Upstream> upstream;
    /// The upstream's name for the tool or prompt, its URI for the resource, or its URI template
    /// for the resource template.
    std::string original;
    /// What the gateway lists.
    std::string listed;
};

/// How a forwarded request ended; holds no std::string, so it may live in a coroutine frame.
struct Gateway::Forwarded {
    Outcome outcome = Outcome::eOk;
    nlohmann::json result;
    nlohmann::json detail;
    /// The JSON-RPC error code the upstream answered with, for Outcome::eUpstreamError.
    int code = 0;
};

void Gateway::resource_not_found(const mcp::Context& context, const std::string& uri,
                                 const std::string& text) {
    // Revision 2026-07-28 names a missing resource with invalid params, earlier revisions with
    // a code of their own; the client's revision decides.
    throw mcp::RequestError(context.request_meta() != nullptr
                                ? mcp::constants::jsonrpc::g_INVALID_PARAMS
                                : mcp::constants::jsonrpc::g_RESOURCE_NOT_FOUND,
                            text, nlohmann::json{{"uri", uri}});
}

void Gateway::fail(const Forwarded& forwarded) {
    if (forwarded.code == mcp::constants::jsonrpc::g_INVALID_PARAMS) {
        throw mcp::RequestError(forwarded.code, forwarded.detail.get<std::string>());
    }
    throw std::runtime_error(forwarded.detail.get<std::string>());
}

/// Watches one call while it is upstream.
class Gateway::WatchGuard {
   public:
    WatchGuard(Gateway& gateway, std::uint64_t call_id, const mcp::Context* context,
               const mcp::CancellationToken& token)
        : gateway_(gateway), call_id_(call_id) {
        gateway_.watch(call_id_, context, token);
    }
    ~WatchGuard() { gateway_.unwatch(call_id_); }
    WatchGuard(const WatchGuard&) = delete;
    WatchGuard& operator=(const WatchGuard&) = delete;

   private:
    Gateway& gateway_;
    std::uint64_t call_id_;
};

Gateway::Gateway(Config config, std::shared_ptr<Logger> logger, EnvLookup env)
    : config_(std::move(config)),
      logger_(std::move(logger)),
      env_(std::move(env)),
      metrics_(std::make_unique<Metrics>(upstream_ids(config_))),
      listen_tls_stamps_(config_.listen_tls ? stamp_listen_tls(*config_.listen_tls)
                                            : std::vector<FileStamp>{}),
      listen_tls_(make_listen_tls(config_)),
      tokens_(config_.client_tokens.empty()
                  ? nullptr
                  : std::make_shared<const TokenTable>(config_.client_tokens)),
      global_limit_(config_.max_inflight_calls),
      call_timeout_ms_(config_.call_timeout.count()),
      running_(config_),
      server_(server_info(), server_capabilities()) {
    // The upstream checks the arguments of its own tools; the gateway checks results only for
    // the shape every tool result has.
    mcp::ToolValidationOptions validation;
    validation.validate_arguments = false;
    validation.validate_structured_content = false;
    server_.set_tool_validation(validation);
    server_.set_page_size(config_.page_size);
    // A client gets the same time to answer an upstream's question in every revision.
    server_.set_reverse_request_timeout(g_QUESTION_WAIT);
    mcp::MrtrOptions waiting;
    waiting.ttl = g_QUESTION_WAIT;
    server_.set_mrtr_options(waiting);
    // Lists and reads are the gateway's view for one client; no cache may share or keep them.
    mcp::CacheHint hint;
    hint.ttlMs = 0;
    hint.scope = mcp::CacheScope::ePrivate;
    for (const auto target :
         {mcp::CacheTarget::eToolsList, mcp::CacheTarget::ePromptsList,
          mcp::CacheTarget::eResourcesList, mcp::CacheTarget::eResourceTemplatesList,
          mcp::CacheTarget::eResourcesRead}) {
        server_.set_cache_hints(target, hint);
    }
    server_.set_completion_provider(
        [this](const mcp::CompleteParams& params) -> mcp::Task<mcp::CompleteResult> {
            return complete(params);
        });
    server_.on_subscribe([this](const mcp::Context& context, std::string_view uri) {
        subscribe_resource(context, std::string(uri));
    });
    server_.on_unsubscribe([this](const mcp::Context& context, std::string_view uri) {
        unsubscribe_resource(context, std::string(uri));
    });
    server_.on_session_end([this](std::uint64_t session_key) { session_ended(session_key); });
    server_.on_listen([this](const mcp::ListenEvent& event) { listen_changed(event); });
}

Gateway::~Gateway() = default;

void Gateway::run() {
    mcp::HttpRunOptions options;
    options.io_threads = config_.io_threads;
    options.event_store_capacity = g_RESUMABLE_EVENTS;
    options.event_store_max_bytes = g_RESUMABLE_BYTES;
    options.configure = [this](mcp::StreamableHttpSessionManager& manager) {
        if (!config_.allowed_origins.empty()) {
            manager.set_allowed_origins(config_.allowed_origins);
        }
        if (!config_.allowed_hosts.empty()) {
            manager.set_allowed_hosts(config_.allowed_hosts);
        }
        {
            std::scoped_lock reload_lock(reload_mutex_);
            if (listen_tls_) {
                manager.set_tls(listen_tls_);
                std::scoped_lock lock(state_mutex_);
                tls_listener_ = &manager;
            }
        }
        if (config_.listen_tls && config_.listen_tls->check_interval.count() > 0) {
            const boost::asio::any_io_executor strand =
                boost::asio::make_strand(manager.get_executor().get());
            boost::asio::co_spawn(strand, check_listen_tls(strand), boost::asio::detached);
        }
        if (config_.client_oauth) {
            const auto& oauth = *config_.client_oauth;
            oauth_ = std::make_shared<ClientTokenChecker>(oauth, make_client_oauth_tls(config_),
                                                          *logger_, *metrics_);
            oauth_->start(manager.get_executor());
            manager.set_protected_resource_metadata(oauth_->metadata());
            if (!oauth.required_scopes.empty()) {
                manager.set_scope_requirements([scopes = oauth.required_scopes](
                                                   const mcp::ScopeRequestContext&) { return scopes; });
            }
            // Configured tokens are checked first, then the token is read as an access token.
            manager.set_async_bearer_token_validator([this, checker = oauth_](std::string_view token) {
                return checker->check(std::string(token), tokens());
            });
        } else if (!config_.client_tokens.empty()) {
            manager.set_bearer_token_validator([this](std::string_view token) {
                auto validation = tokens()->check(token);
                if (!validation.accepted) {
                    metrics_->auth_failed();
                }
                return validation;
            });
        }
    };
    options.on_start = [this](mcp::StreamableHttpSessionManager& manager) -> mcp::Task<void> {
        return start(manager.get_executor());
    };
    options.on_drain_start = [this] { begin_drain(); };
    options.on_shutdown = [this]() -> mcp::Task<void> { return shutdown(); };
    options.drain_timeout = config_.drain_timeout;
    options.shutdown_timeout = config_.shutdown_timeout;
    const std::string host = config_.listen_host == "localhost" ? "127.0.0.1" : config_.listen_host;
    if (config_.insecure_bind && !is_loopback_host(host) && !config_.secured()) {
        logger_->warn("insecure_bind",
                      {{"host", host},
                       {"note", !config_.authenticates() ? "clients are not authenticated"
                                                         : "client tokens travel without TLS"}});
    }
    server_.run_http(host, config_.listen_port, options);
}

void Gateway::stop() {
    {
        std::scoped_lock lock(stdio_mutex_);
        if (stdio_stop_) {
            stdio_stop_();
            return;
        }
    }
    server_.stop();
}

void Gateway::run_stdio() {
    boost::asio::io_context io;
    const mcp::Executor executor(io.get_executor());
    std::shared_ptr<mcp::ITransport> transport = mcp::StdioTransport::create_owning_stdout(executor);
    boost::asio::steady_timer deadline(io);
    bool deadline_set = false;
    const auto request_stop = [this, &io, &deadline, &deadline_set, transport, executor] {
        boost::asio::post(io, [this, &io, &deadline, &deadline_set, transport, executor] {
            if (!deadline_set) {
                deadline_set = true;
                // As run_http() does, the process ends at shutdown_timeout at the latest.
                deadline.expires_after(config_.shutdown_timeout);
                deadline.async_wait([&io](const boost::system::error_code& error) {
                    if (!error) {
                        io.stop();
                    }
                });
            }
            stop_stdio(transport, executor);
        });
    };
    {
        std::scoped_lock lock(stdio_mutex_);
        stdio_stop_ = request_stop;
    }
    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&request_stop](const boost::system::error_code& error, int) {
        if (!error) {
            request_stop();
        }
    });
    std::exception_ptr failure;
    boost::asio::co_spawn(io, serve_stdio(transport, executor), [&](const std::exception_ptr& error) {
        failure = error;
        signals.cancel();
        deadline.cancel();
        // Work the SDK keeps queued after the session ended ends with the
        // loop.
        io.stop();
    });
    std::vector<std::thread> threads;
    for (std::size_t i = 1; i < config_.io_threads; ++i) {
        threads.emplace_back([&io] { io.run(); });
    }
    io.run();
    io.stop();
    for (auto& thread : threads) {
        thread.join();
    }
    {
        std::scoped_lock lock(stdio_mutex_);
        stdio_stop_ = nullptr;
    }
    // What uses the loop ends while its services exist: after a deadline the upstreams and the
    // transport are closed here, and the transport's read of standard input ends with it.
    io.restart();
    if (!stopped_) {
        close_now();
    }
    transport->close();
    io.poll();
    transport.reset();
    io.poll();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

mcp::Task<void> Gateway::serve_stdio(std::shared_ptr<mcp::ITransport> transport,
                                     mcp::Executor executor) {
    std::exception_ptr failure;
    try {
        co_await start(executor);
        if (!draining_) {
            auto serving = server_.run(transport, executor);
            co_await std::move(serving);
        }
    } catch (...) {
        failure = std::current_exception();
    }
    // The client's input ended, or a stop closed it: the calls still running may finish.
    begin_drain();
    co_await wait_for_calls(config_.drain_timeout);
    co_await shutdown();
    transport->close();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

void Gateway::stop_stdio(std::shared_ptr<mcp::ITransport> transport, const mcp::Executor& executor) {
    begin_drain();
    boost::asio::co_spawn(
        executor.get(),
        [this, transport]() -> mcp::Task<void> {
            co_await wait_for_calls(config_.drain_timeout);
            transport->close();
        },
        boost::asio::detached);
}

mcp::Task<void> Gateway::wait_for_calls(std::chrono::milliseconds timeout) {
    auto executor = co_await boost::asio::this_coro::executor;
    boost::asio::steady_timer timer(executor);
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (global_limit_.in_flight() > 0 && std::chrono::steady_clock::now() < until) {
        timer.expires_after(g_SHUTDOWN_POLL);
        boost::system::error_code ignored;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
}

std::uint16_t Gateway::port() const { return server_.bound_port(); }

void Gateway::set_config_file(std::filesystem::path path) { config_file_ = std::move(path); }

std::shared_ptr<const TokenTable> Gateway::tokens() const {
    std::scoped_lock lock(tokens_mutex_);
    return tokens_;
}

ReloadResult Gateway::reload(Config next) {
    std::scoped_lock reload_lock(reload_mutex_);
    ReloadResult result;
    result.changes = compare_configs(running_, next);
    if (draining_) {
        result.error = "the gateway is shutting down";
    } else if (!result.changes.restart.empty()) {
        result.error = "the file changes settings that take a restart";
    }
    // The certificate files are read again on each reload, so that SIGHUP serves renewed ones.
    std::shared_ptr<const mcp::TlsServerContext> tls;
    std::vector<FileStamp> tls_stamps;
    if (result.error.empty() && next.listen_tls) {
        tls_stamps = stamp_listen_tls(*next.listen_tls);
        try {
            tls = make_listen_tls(next);
        } catch (const ConfigError& error) {
            result.error = error.what();
            metrics_->tls_reloaded(false);
            if (next.listen_tls == running_.listen_tls) {
                // The running files were tried: check_listen_tls() waits for them to change.
                listen_tls_stamps_ = std::move(tls_stamps);
            }
        }
    }
    metrics_->config_reloaded(result.error.empty());
    if (!result.error.empty()) {
        nlohmann::json fields = {{"error", result.error}};
        if (!result.changes.restart.empty()) {
            fields["restart_required"] = result.changes.restart;
        }
        logger_->warn("config_reload_refused", std::move(fields));
        return result;
    }
    // New secrets are cleaned from the log before anything of the new file is used.
    logger_->add_secrets(next.secrets);
    logger_->set_level(parse_log_level(next.log_level));
    if (next.client_tokens != running_.client_tokens) {
        auto table = next.client_tokens.empty()
                         ? nullptr
                         : std::make_shared<const TokenTable>(next.client_tokens);
        std::scoped_lock lock(tokens_mutex_);
        tokens_ = std::move(table);
    }
    global_limit_.set_limit(next.max_inflight_calls);
    call_timeout_ms_.store(next.call_timeout.count(), std::memory_order_relaxed);
    if (tls) {
        use_listen_tls(std::move(tls), *next.listen_tls, std::move(tls_stamps));
        metrics_->tls_reloaded(true);
    }
    {
        std::scoped_lock lock(state_mutex_);
        for (const auto& upstream : upstreams_) {
            for (const auto& upstream_config : next.upstreams) {
                if (upstream_config.id == upstream->id()) {
                    upstream->limit().set_limit(upstream_config.max_inflight);
                }
            }
        }
    }
    running_ = std::move(next);
    result.applied = true;
    logger_->info("config_reloaded", {{"changed", result.changes.live}});
    return result;
}

ReloadResult Gateway::reload_file(const std::filesystem::path& path) {
    Config next;
    try {
        next = load_config_file(path, env_);
    } catch (const std::exception& error) {
        ReloadResult result;
        result.error = error.what();
        metrics_->config_reloaded(false);
        logger_->warn("config_reload_refused", {{"error", result.error}});
        return result;
    }
    return reload(std::move(next));
}

mcp::Task<void> Gateway::reload_on_hangup(mcp::Executor executor) {
    auto signals = std::make_shared<boost::asio::signal_set>(executor.get(), SIGHUP);
    {
        // shutdown() sets draining_ before it cancels the wait, so a wait set up after that ends
        // here instead.
        std::scoped_lock lock(state_mutex_);
        if (draining_) {
            co_return;
        }
        hangup_signals_ = signals;
    }
    for (;;) {
        boost::system::error_code error;
        co_await signals->async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, error));
        if (error) {
            co_return;
        }
        reload_file(*config_file_);
    }
}

void Gateway::cancel_hangup_wait() {
    std::scoped_lock lock(state_mutex_);
    if (auto signals = hangup_signals_.lock()) {
        signals->cancel();
    }
}

mcp::Task<void> Gateway::check_listen_tls(boost::asio::any_io_executor strand) {
    auto timer = std::make_shared<boost::asio::steady_timer>(strand);
    {
        // stop_tls_reloads() runs after draining_ is set, so a check set up after it ends here.
        std::scoped_lock lock(state_mutex_);
        if (draining_) {
            co_return;
        }
        tls_check_timer_ = timer;
    }
    for (;;) {
        timer->expires_after(config_.listen_tls->check_interval);
        boost::system::error_code error;
        co_await timer->async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, error));
        if (error || draining_) {
            co_return;
        }
        std::scoped_lock reload_lock(reload_mutex_);
        // A reload keeps TLS on, so running_ has listen.tls.
        const auto& files = *running_.listen_tls;
        auto stamps = stamp_listen_tls(files);
        if (stamps == listen_tls_stamps_) {
            continue;
        }
        try {
            // Built before the call that takes the stamps, which the catch below records.
            auto context = make_listen_tls(running_);
            use_listen_tls(std::move(context), files, std::move(stamps));
            metrics_->tls_reloaded(true);
        } catch (const ConfigError& reason) {
            // Such as a renewal written halfway: the files are tried again once they change.
            listen_tls_stamps_ = std::move(stamps);
            metrics_->tls_reloaded(false);
            logger_->warn("tls_reload_refused", {{"error", reason.what()}});
        }
    }
}

void Gateway::use_listen_tls(std::shared_ptr<const mcp::TlsServerContext> context,
                             const ListenTls& files, std::vector<FileStamp> stamps) {
    listen_tls_ = context;
    listen_tls_stamps_ = std::move(stamps);
    {
        std::scoped_lock lock(state_mutex_);
        if (tls_listener_ != nullptr) {
            try {
                tls_listener_->set_tls(std::move(context));
            } catch (const std::logic_error&) {
                // The listener has closed: the gateway is stopping.
            }
        }
    }
    logger_->info("tls_reloaded", {{"certificate_file", files.certificate_file.string()}});
}

void Gateway::stop_tls_reloads() {
    std::scoped_lock lock(state_mutex_);
    tls_listener_ = nullptr;
    if (auto timer = tls_check_timer_.lock()) {
        // On the timer's strand, where check_listen_tls() runs: a wait it starts after this has
        // seen draining_ set.
        boost::asio::post(timer->get_executor(), [timer] { timer->cancel(); });
    }
}

void Gateway::start_admin(const mcp::Executor& executor) {
    if (!config_.admin_enabled) {
        return;
    }
    admin_ = std::make_unique<AdminServer>(executor, [this](std::string_view path) {
        AdminResponse response;
        if (path == "/metrics") {
            response.content_type = "text/plain; version=0.0.4; charset=utf-8";
            response.body = metrics_->render();
        } else if (path == "/healthz") {
            response.body = "ok\n";
        } else if (path == "/readyz") {
            const auto state = readiness();
            response.status = state.at("ready").get<bool>() ? 200 : 503;
            response.content_type = "application/json";
            response.body = state.dump() + "\n";
        } else {
            response.status = 404;
            response.body = "not found\n";
        }
        return response;
    });
    const std::string host = config_.admin_host == "localhost" ? "127.0.0.1" : config_.admin_host;
    admin_->start(host, config_.admin_port);
    admin_port_ = admin_->port();
    logger_->info("admin_listening", {{"host", host}, {"port", admin_port_.load()}});
}

mcp::Task<void> Gateway::start(mcp::Executor executor) {
    if (config_file_) {
        boost::asio::co_spawn(executor.get(), reload_on_hangup(executor), boost::asio::detached);
    }
    auto timer = std::make_shared<boost::asio::steady_timer>(executor.get());
    {
        // The upstreams start with the in-flight limits of the reloads so far.
        std::scoped_lock reload_lock(reload_mutex_);
        std::scoped_lock lock(state_mutex_);
        for (const auto& upstream_config : running_.upstreams) {
            auto upstream = std::make_shared<Upstream>(upstream_config, config_, executor, *logger_,
                                                       *metrics_, env_);
            upstream->on_resource_updated(
                [this, id = upstream_config.id](const std::string& uri) { resource_updated(id, uri); });
            upstreams_.push_back(std::move(upstream));
        }
        registered_.assign(upstreams_.size(), false);
        start_timer_ = timer;
    }
    {
        std::scoped_lock lock(watch_mutex_);
        executor_ = executor;
    }
    start_admin(executor);
    std::size_t round = 0;
    for (;;) {
        bool missing_required = false;
        for (std::size_t i = 0; i < upstreams_.size() && !draining_; ++i) {
            const auto upstream = upstreams_[i];
            {
                std::scoped_lock lock(state_mutex_);
                // An optional upstream gets one attempt: until a restart it is left out.
                if (registered_[i] || (round > 0 && !upstream->config().required)) {
                    continue;
                }
            }
            bool started = false;
            try {
                Catalog catalog = co_await upstream->start();
                register_catalog(upstream, catalog);
                started = true;
            } catch (const std::exception& error) {
                // A start that a stop ended is not a failure of the upstream.
                if (!draining_) {
                    logger_->warn("upstream_start_failed", {{"upstream", upstream->id()},
                                                            {"required", upstream->config().required},
                                                            {"error", error.what()}});
                }
            }
            if (started) {
                std::scoped_lock lock(state_mutex_);
                registered_[i] = true;
            } else if (upstream->config().required) {
                missing_required = true;
            }
        }
        if (!missing_required || draining_) {
            break;
        }
        const auto delay =
            restart_backoff(round++, config_.restart_backoff_initial, config_.restart_backoff_max, 0.5);
        timer->expires_after(delay);
        boost::system::error_code ignored;
        co_await timer->async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
    if (draining_) {
        co_return;
    }
    for (const auto& upstream : upstreams_) {
        upstream->supervise();
    }
    started_ = true;
    logger_->info("gateway_ready", {{"upstreams", upstreams_.size()}});
}

void Gateway::register_catalog(const std::shared_ptr<Upstream>& upstream, Catalog& catalog) {
    auto& upstream_metrics = upstream->metrics();
    std::size_t registered = 0;
    const auto refuse = [&](std::string_view kind, const std::string& name,
                            const std::exception& error) {
        upstream_metrics.catalog_excluded.fetch_add(1);
        logger_->warn(
            "catalog_entry_skipped",
            {{"upstream", upstream->id()}, {"kind", kind}, {"name", name}, {"reason", error.what()}});
    };
    for (auto& entry : catalog.tools) {
        auto route = std::make_shared<const Route>(
            Route{upstream, std::move(entry.original_name), entry.tool.name});
        try {
            server_.add_raw_tool(
                entry.tool,
                [this, route](mcp::Context& context, const nlohmann::json& arguments)
                    -> mcp::Task<nlohmann::json> { return forward_tool(route, context, arguments); });
            ++registered;
        } catch (const std::exception& error) {
            refuse("tool", entry.tool.name, error);
        }
    }
    for (auto& entry : catalog.prompts) {
        auto route = std::make_shared<const Route>(
            Route{upstream, std::move(entry.original_name), entry.prompt.name});
        try {
            server_.add_prompt<nlohmann::json, nlohmann::json>(
                entry.prompt,
                [this, route](mcp::Context& context,
                              nlohmann::json params) -> mcp::Task<nlohmann::json> {
                    return forward_prompt(route, context, std::move(params));
                });
            {
                std::scoped_lock lock(state_mutex_);
                prompt_routes_[route->listed] = route;
            }
            ++registered;
        } catch (const std::exception& error) {
            refuse("prompt", entry.prompt.name, error);
        }
    }
    for (auto& entry : catalog.resources) {
        auto route = std::make_shared<const Route>(
            Route{upstream, std::move(entry.original_uri), entry.resource.uri});
        try {
            server_.add_resource<nlohmann::json, nlohmann::json>(
                entry.resource,
                [this, route](mcp::Context& context, nlohmann::json) -> mcp::Task<nlohmann::json> {
                    return forward_resource(route, context);
                });
            ++registered;
        } catch (const std::exception& error) {
            refuse("resource", entry.resource.uri, error);
        }
    }
    for (auto& entry : catalog.templates) {
        auto route = std::make_shared<const Route>(
            Route{upstream, std::move(entry.original_template), entry.resource_template.uriTemplate});
        try {
            server_.add_resource_template<nlohmann::json, nlohmann::json>(
                entry.resource_template,
                [this, route](mcp::Context& context,
                              nlohmann::json params) -> mcp::Task<nlohmann::json> {
                    return forward_template_read(route, context, std::move(params));
                });
            {
                std::scoped_lock lock(state_mutex_);
                template_routes_[route->listed] = route;
            }
            ++registered;
        } catch (const std::exception& error) {
            refuse("resource template", entry.resource_template.uriTemplate, error);
        }
    }
    upstream_metrics.catalog_items = registered;
    logger_->info("upstream_ready", {{"upstream", upstream->id()},
                                     {"tools", catalog.tools.size()},
                                     {"prompts", catalog.prompts.size()},
                                     {"resources", catalog.resources.size()},
                                     {"resource_templates", catalog.templates.size()},
                                     {"registered", registered},
                                     {"excluded", upstream_metrics.catalog_excluded.load()}});
}

mcp::Task<Gateway::Forwarded> Gateway::forward(std::shared_ptr<const Route> route, Method method,
                                               nlohmann::json params, mcp::Context* context) {
    const auto call_id = next_call_id_.fetch_add(1, std::memory_order_relaxed);
    const auto started = std::chrono::steady_clock::now();
    auto& upstream = *route->upstream;
    const std::chrono::milliseconds timeout(call_timeout_ms_.load(std::memory_order_relaxed));
    Forwarded forwarded;
    bool sent = false;
    std::chrono::nanoseconds upstream_time{0};
    if (draining_) {
        forwarded.outcome = Outcome::eShuttingDown;
        forwarded.detail = "the gateway is not taking new calls";
    } else if (!upstream.available()) {
        forwarded.outcome = Outcome::eUnavailable;
        forwarded.detail = "the upstream is not available";
    } else {
        Refusal refused = Refusal::eNone;
        auto permit = admit(global_limit_, upstream.limit(), &refused);
        if (!permit) {
            forwarded.outcome = Outcome::eBusy;
            forwarded.detail = refused == Refusal::eGlobal
                                   ? "the gateway's limit of " + std::to_string(global_limit_.limit()) +
                                         " calls in flight is reached"
                                   : "the limit of " + std::to_string(upstream.limit().limit()) +
                                         " calls in flight to this upstream is reached";
        } else {
            const auto sent_at = std::chrono::steady_clock::now();
            sent = true;
            mcp::RequestOptions options;
            options.timeout = timeout;
            std::optional<WatchGuard> watching;
            if (context != nullptr) {
                options.cancellation.emplace();
                watching.emplace(*this, call_id, context, *options.cancellation);
            }
            auto executor = co_await boost::asio::this_coro::executor;
            // The upstream is asked for progress only when the client asked for it.
            std::shared_ptr<ProgressRelay> relay;
            if (context != nullptr && context->progress_token()) {
                relay = std::make_shared<ProgressRelay>(*context, executor, *metrics_);
                options.on_progress = [relay](const mcp::ProgressNotificationParams& progress) {
                    relay->push(progress);
                };
            }
            // The upstream may ask what the client declared it can answer.
            std::shared_ptr<InputBridge> bridge;
            if (context != nullptr && upstream.asks_in_results()) {
                if (auto capabilities = InputBridge::relayable(context->client_capabilities())) {
                    bridge = std::make_shared<InputBridge>(executor, timeout);
                    options.input_answerer = bridge->answerer(std::move(*capabilities));
                    // The bridge keeps the call timeout for the time not spent waiting for the
                    // client; this bounds the whole call.
                    options.timeout = timeout + g_QUESTION_WAIT * options.max_input_rounds;
                }
            }
            try {
                if (bridge) {
                    auto request = upstream.request(method_label(method), std::move(params), options);
                    forwarded.result = co_await InputBridge::run(bridge, std::move(request), *context,
                                                                 *options.cancellation);
                } else {
                    forwarded.result =
                        co_await upstream.request(method_label(method), std::move(params), options);
                }
            } catch (const mcp::McpError& error) {
                if (bridge && bridge->timed_out()) {
                    forwarded.outcome = Outcome::eTimeout;
                } else if (options.cancellation && options.cancellation->is_cancelled()) {
                    forwarded.outcome = Outcome::eCancelled;
                } else {
                    forwarded.outcome = classify(error);
                }
                forwarded.detail = error.message();
                if (forwarded.outcome == Outcome::eUpstreamError) {
                    forwarded.code = error.code();
                }
            } catch (const std::exception& error) {
                forwarded.outcome =
                    bridge && bridge->timed_out() ? Outcome::eTimeout : Outcome::eUpstreamError;
                forwarded.detail = error.what();
            }
            upstream_time = std::chrono::steady_clock::now() - sent_at;
            if (relay) {
                co_await relay->close();
            }
            upstream.record_call(forwarded.outcome != Outcome::eUnavailable &&
                                 forwarded.outcome != Outcome::eTimeout);
            if (forwarded.outcome == Outcome::eOk && !forwarded.result.is_object()) {
                forwarded.outcome = Outcome::eUpstreamError;
                forwarded.detail = "the upstream's result is not an object";
            }
            // The secrets of the configuration belong to the operator: a client never sees one,
            // even when an upstream returns it.
            if (forwarded.outcome == Outcome::eOk) {
                logger_->redactor().apply_to(forwarded.result);
            }
        }
    }
    auto& upstream_metrics = upstream.metrics();
    upstream_metrics.count(method, forwarded.outcome);
    upstream_metrics.total_seconds.observe(std::chrono::steady_clock::now() - started);
    if (sent) {
        upstream_metrics.upstream_seconds.observe(upstream_time);
    }
    switch (forwarded.outcome) {
        case Outcome::eBusy:
            metrics_->reject(Rejection::eBusy);
            break;
        case Outcome::eTooLarge:
            metrics_->reject(Rejection::eTooLarge);
            break;
        case Outcome::eShuttingDown:
            metrics_->reject(Rejection::eShuttingDown);
            break;
        default:
            break;
    }
    if (logger_->enabled(is_failure(forwarded.outcome) ? LogLevel::eWarn : LogLevel::eInfo)) {
        const auto duration =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
                .count();
        nlohmann::json fields = {{"request_id", call_id},
                                 {"upstream", upstream.id()},
                                 {"method", method_label(method)},
                                 {"name", route->listed},
                                 {"outcome", outcome_label(forwarded.outcome)},
                                 {"duration_ms", duration}};
        if (context != nullptr && !context->principal().empty()) {
            fields["principal"] = std::string(context->principal());
        }
        logger_->log(is_failure(forwarded.outcome) ? LogLevel::eWarn : LogLevel::eInfo, "call",
                     std::move(fields));
    }
    if (is_failure(forwarded.outcome)) {
        std::string text;
        switch (forwarded.outcome) {
            case Outcome::eUpstreamError:
                text = std::string(g_TEXT_UPSTREAM_ERROR);
                break;
            case Outcome::eUnavailable:
                text = std::string(g_TEXT_UNAVAILABLE);
                break;
            case Outcome::eTimeout:
                text = std::string(g_TEXT_TIMED_OUT) + ": no answer within " +
                       std::to_string(timeout.count()) + " ms";
                forwarded.detail = nullptr;
                break;
            case Outcome::eBusy:
                text = std::string(g_TEXT_BUSY);
                break;
            case Outcome::eTooLarge:
                text = std::string(g_TEXT_TOO_LARGE) + ": the answer is larger than " +
                       std::to_string(config_.response_cap_bytes()) + " bytes";
                forwarded.detail = nullptr;
                break;
            case Outcome::eShuttingDown:
                text = std::string(g_TEXT_SHUTTING_DOWN);
                break;
            case Outcome::eCancelled:
                text = std::string(g_TEXT_CANCELLED);
                forwarded.detail = nullptr;
                break;
            case Outcome::eOk:
                break;
        }
        if (forwarded.detail.is_string()) {
            std::string detail = forwarded.detail.get<std::string>();
            cut_to_chars(detail, g_MAX_DETAIL_CHARS);
            text += ": " + detail;
        }
        forwarded.detail = logger_->redactor().apply(std::move(text));
    }
    co_return forwarded;
}

mcp::Task<nlohmann::json> Gateway::forward_tool(std::shared_ptr<const Route> route,
                                                mcp::Context& context,
                                                const nlohmann::json& arguments) {
    nlohmann::json params = nlohmann::json::object();
    params["name"] = route->original;
    params["arguments"] = arguments;
    Forwarded forwarded = co_await forward(route, Method::eToolsCall, std::move(params), &context);
    if (is_failure(forwarded.outcome)) {
        co_return tool_error(forwarded.detail.get<std::string>());
    }
    sanitize_result(forwarded.result);
    co_return std::move(forwarded.result);
}

mcp::Task<nlohmann::json> Gateway::forward_prompt(std::shared_ptr<const Route> route,
                                                  mcp::Context& context, nlohmann::json params) {
    nlohmann::json upstream_params = nlohmann::json::object();
    upstream_params["name"] = route->original;
    const auto arguments = params.find("arguments");
    if (arguments != params.end() && !arguments->is_null()) {
        upstream_params["arguments"] = *arguments;
    }
    Forwarded forwarded =
        co_await forward(route, Method::ePromptsGet, std::move(upstream_params), &context);
    if (is_failure(forwarded.outcome)) {
        fail(forwarded);
    }
    sanitize_result(forwarded.result);
    co_return std::move(forwarded.result);
}

mcp::Task<nlohmann::json> Gateway::forward_resource(std::shared_ptr<const Route> route,
                                                    mcp::Context& context) {
    nlohmann::json upstream_params = nlohmann::json::object();
    upstream_params["uri"] = route->original;
    Forwarded forwarded =
        co_await forward(route, Method::eResourcesRead, std::move(upstream_params), &context);
    if (is_failure(forwarded.outcome)) {
        if (forwarded.code == mcp::constants::jsonrpc::g_RESOURCE_NOT_FOUND ||
            forwarded.code == mcp::constants::jsonrpc::g_INVALID_PARAMS) {
            resource_not_found(context, route->listed, forwarded.detail.get<std::string>());
        }
        fail(forwarded);
    }
    sanitize_result(forwarded.result);
    map_content_uris(forwarded.result, route->upstream->id());
    co_return std::move(forwarded.result);
}

std::shared_ptr<const Gateway::Route> Gateway::template_read_route(const Route& route,
                                                                   const nlohmann::json& params) {
    const auto uri = params.find("uri");
    if (uri == params.end() || !uri->is_string()) {
        return nullptr;
    }
    auto decoded = decode_resource_uri(uri->get_ref<const std::string&>());
    // The SDK matched the URI to the template, so it holds the template's prefix.
    if (!decoded || decoded->upstream != route.upstream->id()) {
        return nullptr;
    }
    return std::make_shared<const Route>(
        Route{route.upstream, std::move(decoded->original), uri->get<std::string>()});
}

mcp::Task<nlohmann::json> Gateway::forward_template_read(std::shared_ptr<const Route> route,
                                                         mcp::Context& context, nlohmann::json params) {
    auto read = template_read_route(*route, params);
    if (!read) {
        resource_not_found(context, params.value("uri", ""),
                           "the URI names no resource of this template's server");
    }
    co_return co_await forward_resource(std::move(read), context);
}

mcp::Task<mcp::CompleteResult> Gateway::complete(const mcp::CompleteParams& params) {
    const auto* prompt = std::get_if<mcp::PromptReference>(&params.ref);
    const auto* resource = std::get_if<mcp::ResourceTemplateReference>(&params.ref);
    if (prompt == nullptr && resource == nullptr) {
        co_return no_completions();
    }
    std::shared_ptr<const Route> route;
    {
        std::scoped_lock lock(state_mutex_);
        const auto& routes = prompt != nullptr ? prompt_routes_ : template_routes_;
        const auto found = routes.find(prompt != nullptr ? prompt->name : resource->uri);
        if (found != routes.end()) {
            route = found->second;
        }
    }
    if (!route) {
        throw mcp::RequestError(mcp::constants::jsonrpc::g_INVALID_PARAMS,
                                prompt != nullptr ? "Unknown prompt" : "Unknown resource template");
    }
    if (!route->upstream->completes()) {
        co_return no_completions();
    }
    nlohmann::json upstream_params = params;
    upstream_params["ref"][prompt != nullptr ? "name" : "uri"] = route->original;
    upstream_params.erase("_meta");
    Forwarded forwarded =
        co_await forward(route, Method::eCompletion, std::move(upstream_params), nullptr);
    if (is_failure(forwarded.outcome)) {
        fail(forwarded);
    }
    const auto completion = forwarded.result.find("completion");
    if (completion == forwarded.result.end() || !completion->is_object()) {
        throw std::runtime_error(std::string(g_TEXT_UPSTREAM_ERROR) +
                                 ": the upstream's completion result has no completion object");
    }
    mcp::CompleteResult result;
    try {
        result.completion = completion->get<mcp::CompletionResultDetails>();
    } catch (const nlohmann::json::exception&) {
        throw std::runtime_error(std::string(g_TEXT_UPSTREAM_ERROR) +
                                 ": the upstream's completion result is malformed");
    }
    co_return result;
}

Gateway::SubscriptionTarget Gateway::subscription_target(const std::string& uri, int not_found) const {
    SubscriptionTarget target;
    if (auto decoded = decode_resource_uri(uri)) {
        std::scoped_lock lock(state_mutex_);
        for (std::size_t i = 0; i < upstreams_.size(); ++i) {
            if (registered_[i] && upstreams_[i]->id() == decoded->upstream) {
                target.upstream = upstreams_[i];
                target.original = std::move(decoded->original);
                break;
            }
        }
    }
    if (!target.upstream) {
        throw mcp::RequestError(not_found, "no server of the gateway serves this resource",
                                nlohmann::json{{"uri", uri}});
    }
    if (!target.upstream->subscribes()) {
        throw mcp::RequestError(mcp::constants::jsonrpc::g_INVALID_PARAMS,
                                "the server of this resource does not send its updates",
                                nlohmann::json{{"uri", uri}});
    }
    return target;
}

void Gateway::subscribe_resource(const mcp::Context& context, const std::string& uri) {
    // Only revisions before 2026-07-28 have resources/subscribe, and they name a missing resource
    // with a code of their own.
    auto target = subscription_target(uri, mcp::constants::jsonrpc::g_RESOURCE_NOT_FOUND);
    std::scoped_lock lock(subscriptions_mutex_);
    auto& held = subscribed_[context.session_key()];
    if (held.contains(uri)) {
        return;
    }
    if (!target.upstream->subscribe(target.original)) {
        if (held.empty()) {
            subscribed_.erase(context.session_key());
        }
        throw mcp::RequestError(mcp::constants::jsonrpc::g_INVALID_PARAMS,
                                "too many resources of this server are subscribed",
                                nlohmann::json{{"uri", uri}});
    }
    held.emplace(uri, std::move(target));
}

void Gateway::unsubscribe_resource(const mcp::Context& context, const std::string& uri) {
    std::optional<SubscriptionTarget> ended;
    {
        std::scoped_lock lock(subscriptions_mutex_);
        const auto session = subscribed_.find(context.session_key());
        if (session == subscribed_.end()) {
            return;
        }
        auto node = session->second.extract(uri);
        if (node.empty()) {
            return;
        }
        ended = std::move(node.mapped());
        if (session->second.empty()) {
            subscribed_.erase(session);
        }
    }
    ended->upstream->unsubscribe(ended->original);
}

void Gateway::session_ended(std::uint64_t session_key) {
    std::map<std::string, SubscriptionTarget> ended;
    {
        std::scoped_lock lock(subscriptions_mutex_);
        auto node = subscribed_.extract(session_key);
        if (node.empty()) {
            return;
        }
        ended = std::move(node.mapped());
    }
    for (const auto& [uri, target] : ended) {
        target.upstream->unsubscribe(target.original);
    }
}

void Gateway::listen_changed(const mcp::ListenEvent& event) {
    if (event.kind == mcp::ListenEventKind::eClosed) {
        std::vector<SubscriptionTarget> targets;
        {
            std::scoped_lock lock(subscriptions_mutex_);
            auto node = listened_.extract(event.stream);
            if (node.empty()) {
                return;
            }
            targets = std::move(node.mapped());
        }
        for (const auto& target : targets) {
            target.upstream->unsubscribe(target.original);
        }
        return;
    }
    if (event.resource_uris.empty()) {
        return;
    }
    std::vector<SubscriptionTarget> targets;
    targets.reserve(event.resource_uris.size());
    for (const auto& uri : event.resource_uris) {
        // Revision 2026-07-28 names a missing resource with invalid params.
        targets.push_back(subscription_target(uri, mcp::constants::jsonrpc::g_INVALID_PARAMS));
    }
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (!targets[i].upstream->subscribe(targets[i].original)) {
            for (std::size_t done = 0; done < i; ++done) {
                targets[done].upstream->unsubscribe(targets[done].original);
            }
            throw mcp::RequestError(mcp::constants::jsonrpc::g_INVALID_PARAMS,
                                    "too many resources of this server are subscribed",
                                    nlohmann::json{{"uri", event.resource_uris[i]}});
        }
    }
    std::scoped_lock lock(subscriptions_mutex_);
    listened_[event.stream] = std::move(targets);
}

void Gateway::resource_updated(const std::string& upstream, const std::string& uri) {
    std::optional<mcp::Executor> executor;
    {
        std::scoped_lock lock(watch_mutex_);
        executor = executor_;
    }
    if (!executor || stopped_) {
        return;
    }
    boost::asio::co_spawn(
        executor->get(),
        send_update(std::make_shared<const std::string>(encode_resource_uri(upstream, uri))),
        boost::asio::detached);
}

mcp::Task<void> Gateway::send_update(std::shared_ptr<const std::string> uri) {
    try {
        co_await server_.notify_resource_updated(*uri);
    } catch (const std::exception& error) {
        logger_->debug("resource_update_failed", {{"uri", *uri}, {"error", error.what()}});
    }
}

void Gateway::watch(std::uint64_t call_id, const mcp::Context* context,
                    const mcp::CancellationToken& token) {
    std::scoped_lock lock(watch_mutex_);
    watched_.emplace(call_id, Watched{context, token});
    if (!sweeping_ && executor_) {
        sweeping_ = true;
        boost::asio::co_spawn(executor_->get(), sweep_cancelled(), boost::asio::detached);
    }
}

void Gateway::unwatch(std::uint64_t call_id) {
    std::scoped_lock lock(watch_mutex_);
    watched_.erase(call_id);
}

mcp::Task<void> Gateway::sweep_cancelled() {
    auto executor = co_await boost::asio::this_coro::executor;
    boost::asio::steady_timer timer(executor);
    for (;;) {
        timer.expires_after(g_CANCEL_SWEEP);
        boost::system::error_code ignored;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
        std::vector<mcp::CancellationToken> cancelled;
        {
            std::scoped_lock lock(watch_mutex_);
            if (watched_.empty()) {
                sweeping_ = false;
                co_return;
            }
            for (const auto& [id, watched] : watched_) {
                if (watched.context->is_cancelled() && !watched.token.is_cancelled()) {
                    cancelled.push_back(watched.token);
                }
            }
        }
        // cancel() tells the upstream, so it runs outside the lock.
        for (const auto& token : cancelled) {
            token.cancel("cancelled by the client");
        }
    }
}

void Gateway::begin_drain() {
    {
        // A start waiting to try a required upstream again ends now.
        std::scoped_lock lock(state_mutex_);
        if (auto timer = start_timer_.lock()) {
            timer->cancel();
        }
    }
    const bool draining = draining_.exchange(true);
    stop_tls_reloads();
    if (draining) {
        return;
    }
    logger_->info("gateway_draining", {{"drain_timeout_ms", config_.drain_timeout.count()}});
}

std::vector<std::shared_ptr<Upstream>> Gateway::close_services() {
    draining_ = true;
    std::vector<std::shared_ptr<Upstream>> upstreams;
    {
        std::scoped_lock lock(state_mutex_);
        upstreams = upstreams_;
        if (auto timer = start_timer_.lock()) {
            timer->cancel();
        }
    }
    cancel_hangup_wait();
    stop_tls_reloads();
    if (oauth_) {
        oauth_->stop();
    }
    // The admin listener's acceptor belongs to the event loop, which run_http() destroys when it
    // returns: it is closed and released here, while the loop still runs.
    if (admin_) {
        admin_->close();
        admin_.reset();
    }
    for (const auto& upstream : upstreams) {
        upstream->close();
    }
    return upstreams;
}

mcp::Task<void> Gateway::shutdown() {
    draining_ = true;
    if (stopped_) {
        co_return;
    }
    const auto upstreams = close_services();
    // The launched servers are asked to exit; each gets its standard input closed, then SIGTERM,
    // then SIGKILL. The wait is shared, so it does not grow with their number.
    const auto children = [&upstreams] {
        std::int64_t running = 0;
        for (const auto& upstream : upstreams) {
            running += upstream->running_children();
        }
        return running;
    };
    auto executor = co_await boost::asio::this_coro::executor;
    boost::asio::steady_timer timer(executor);
    const auto deadline = std::chrono::steady_clock::now() + config_.upstream_close_timeout;
    while (children() > 0 && std::chrono::steady_clock::now() < deadline) {
        timer.expires_after(g_SHUTDOWN_POLL);
        boost::system::error_code ignored;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
    for (const auto& upstream : upstreams) {
        upstream->release();
    }
    stopped_ = true;
    logger_->info("gateway_stopped", {{"children_running", children()}});
}

void Gateway::close_now() {
    std::int64_t children = 0;
    for (const auto& upstream : close_services()) {
        upstream->release();
        children += upstream->running_children();
    }
    stopped_ = true;
    logger_->warn("shutdown_timeout_reached",
                  {{"shutdown_timeout_ms", config_.shutdown_timeout.count()}});
    logger_->info("gateway_stopped", {{"children_running", children}});
}

bool Gateway::ready() const {
    if (!started_ || draining_) {
        return false;
    }
    std::scoped_lock lock(state_mutex_);
    for (std::size_t i = 0; i < upstreams_.size(); ++i) {
        if (upstreams_[i]->config().required && (!registered_[i] || !upstreams_[i]->available())) {
            return false;
        }
    }
    return true;
}

nlohmann::json Gateway::readiness() const {
    nlohmann::json state = nlohmann::json::object();
    state["ready"] = ready();
    state["draining"] = draining_.load();
    nlohmann::json upstreams = nlohmann::json::object();
    std::scoped_lock lock(state_mutex_);
    for (std::size_t i = 0; i < upstreams_.size(); ++i) {
        const auto& upstream = upstreams_[i];
        upstreams[upstream->id()] = {{"required", upstream->config().required},
                                     {"listed", static_cast<bool>(registered_[i])},
                                     {"available", registered_[i] && upstream->available()}};
    }
    for (const auto& upstream_config : config_.upstreams) {
        if (!upstreams.contains(upstream_config.id)) {
            upstreams[upstream_config.id] = {
                {"required", upstream_config.required}, {"listed", false}, {"available", false}};
        }
    }
    state["upstreams"] = std::move(upstreams);
    return state;
}

}  // namespace junction
