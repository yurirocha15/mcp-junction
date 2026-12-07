#include "upstream.hpp"

#include "log.hpp"
#include "metrics.hpp"
#include "tls.hpp"

#include <junction/version.hpp>

#include <mcp/auth/client_credentials.hpp>
#include <mcp/auth/token_store.hpp>
#include <mcp/client/endpoint.hpp>
#include <mcp/client/error.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/transport/http_client.hpp>
#include <mcp/transport/transport.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <iterator>
#include <optional>
#include <random>
#include <string_view>
#include <utility>

namespace junction {

namespace {

constexpr std::size_t g_MAX_STDERR_LINE = 1024;
constexpr std::string_view g_CLOSED_MESSAGE = "Client transport is closed";

double next_jitter() {
    thread_local std::mt19937 generator{std::random_device{}()};
    return std::uniform_real_distribution<double>(0.0, 1.0)(generator);
}

mcp::ClientProtocol protocol_of(UpstreamProtocol protocol) {
    switch (protocol) {
        case UpstreamProtocol::eModern:
            return mcp::ClientProtocol::pinned("2026-07-28");
        case UpstreamProtocol::eLegacy:
            return mcp::ClientProtocol::legacy();
        case UpstreamProtocol::eAuto:
            break;
    }
    return mcp::ClientProtocol::automatic();
}

/// Reads every page of one list method into @p builder.
mcp::Task<void> walk_list(std::shared_ptr<mcp::Client> client, std::string_view method,
                          std::string_view member, CatalogBuilder* builder,
                          void (CatalogBuilder::*add)(const nlohmann::json&), std::size_t max_pages) {
    nlohmann::json cursor;
    for (std::size_t page = 0;; ++page) {
        if (page > max_pages) {
            throw CatalogError("an upstream list goes on for more pages than it has entries");
        }
        nlohmann::json params = nlohmann::json::object();
        if (cursor.is_string()) {
            params["cursor"] = cursor;
        }
        mcp::RequestOptions options;
        options.cache_mode = mcp::CacheMode::eBypass;
        nlohmann::json result = co_await client->send_request(method, params, options);
        builder->add_page(result.dump().size());
        const auto items = result.find(member);
        if (items != result.end() && items->is_array()) {
            for (const auto& item : *items) {
                (builder->*add)(item);
            }
        }
        const auto next = result.find("nextCursor");
        if (next == result.end() || !next->is_string()) {
            co_return;
        }
        cursor = *next;
    }
}

/// The client credentials grant of @p upstream: its credentials, and the origins it may fetch
/// metadata and tokens from, its own among them.
mcp::auth::ClientCredentialsConfig oauth_settings(const UpstreamConfig& upstream,
                                                  std::shared_ptr<const mcp::TlsClientContext> tls) {
    const auto& oauth = *upstream.oauth;
    mcp::auth::ClientCredentialsConfig settings;
    settings.server_url = upstream.url;
    settings.client.client_id = oauth.client_id;
    if (!oauth.client_secret.empty()) {
        settings.client.client_secret = oauth.client_secret;
    }
    if (!oauth.private_key.empty()) {
        mcp::auth::PrivateKeyJwtConfig key;
        key.private_key_pem = oauth.private_key;
        if (!oauth.key_id.empty()) {
            key.key_id = oauth.key_id;
        }
        settings.client.private_key_jwt = std::move(key);
    }
    if (!oauth.method.empty()) {
        settings.client.method = oauth.method;
    }
    if (!oauth.scope.empty()) {
        settings.scope = oauth.scope;
    }
    const auto authority = upstream.url.find("://") + 3;
    settings.policy.allowed_origins.push_back(
        upstream.url.substr(0, upstream.url.find_first_of("/?#", authority)));
    for (const auto& origin : oauth.authorization_servers) {
        settings.policy.allowed_origins.push_back(origin);
    }
    // The configuration allows an http:// server only on a loopback host.
    settings.policy.allow_plain_http_loopback = upstream.url.rfind("http://", 0) == 0;
    settings.tls = std::move(tls);
    return settings;
}

/// Counts a call on its session while it is in flight.
class InFlightCall {
   public:
    explicit InFlightCall(std::atomic<std::size_t>& calls) : calls_(calls) {
        calls_.fetch_add(1, std::memory_order_relaxed);
    }
    ~InFlightCall() { calls_.fetch_sub(1, std::memory_order_relaxed); }

    InFlightCall(const InFlightCall&) = delete;
    InFlightCall& operator=(const InFlightCall&) = delete;

   private:
    std::atomic<std::size_t>& calls_;
};

}  // namespace

std::chrono::milliseconds restart_backoff(std::size_t attempt, std::chrono::milliseconds initial,
                                          std::chrono::milliseconds max, double jitter) {
    double base = static_cast<double>(initial.count());
    for (std::size_t i = 0; i < attempt && base < static_cast<double>(max.count()); ++i) {
        base *= 2;
    }
    base = std::min(base, static_cast<double>(max.count()));
    const double spread = 0.8 + 0.4 * std::clamp(jitter, 0.0, 1.0);
    const double delay = std::min(base * spread, static_cast<double>(max.count()));
    return std::chrono::milliseconds(static_cast<std::int64_t>(std::llround(delay)));
}

std::map<std::string, std::string> child_environment(const UpstreamConfig& config,
                                                     const EnvLookup& env) {
    std::map<std::string, std::string> variables;
    for (const char* name : {"PATH", "HOME", "LANG", "TZ"}) {
        if (auto value = env(name)) {
            variables[name] = *value;
        }
    }
    for (const auto& [name, value] : config.env) {
        variables[name] = value;
    }
    return variables;
}

struct Upstream::Session {
    explicit Session(std::size_t slot) : index(slot) {}

    std::size_t index;
    std::mutex mutex;
    std::shared_ptr<mcp::Client> client;
    /// Calls may go to this session.
    std::atomic<bool> up{false};
    /// Counts the clients built for this session; a process end of an older one is ignored.
    std::atomic<std::uint64_t> generation{0};
    /// Process ends of the current client, which the SDK restarts within max_restarts.
    std::atomic<std::size_t> exits{0};
    /// The current client has connected and read its catalog.
    std::atomic<bool> serving{false};
    /// Calls in flight on this session.
    std::atomic<std::size_t> calls{0};
    std::size_t rebuild_attempt = 0;
    std::shared_ptr<boost::asio::steady_timer> timer;

    std::shared_ptr<mcp::Client> current() {
        std::scoped_lock lock(mutex);
        return client;
    }
};

Upstream::Upstream(UpstreamConfig config, const Config& global, const mcp::Executor& executor,
                   Logger& logger, Metrics& metrics, EnvLookup env)
    : config_(std::move(config)),
      global_(global),
      executor_(executor),
      logger_(logger),
      metrics_(metrics),
      upstream_metrics_(&metrics.upstream(config_.id)),
      env_(std::move(env)),
      tls_(make_upstream_tls(global, config_)),
      tokens_(config_.oauth ? std::make_shared<mcp::auth::InMemoryTokenStore>() : nullptr),
      limit_(config_.max_inflight),
      circuit_(global.circuit_failure_threshold, global.circuit_open_time) {
    for (std::size_t i = 0; i < config_.clients; ++i) {
        sessions_.push_back(std::make_shared<Session>(i));
    }
}

Upstream::~Upstream() = default;

std::shared_ptr<mcp::Client> Upstream::make_client(const std::shared_ptr<Session>& session) {
    const std::uint64_t generation = ++session->generation;
    session->exits = 0;
    session->serving = false;

    mcp::ClientOptions options;
    options.protocol = protocol_of(config_.protocol);
    options.request_timeout = global_.call_timeout;
    // The gateway passes results on without checking them against output schemas.
    options.validate_tool_schemas = false;
    std::weak_ptr<Upstream> weak = weak_from_this();
    options.on_protocol_error = [weak](const mcp::Error& error) {
        if (auto self = weak.lock()) {
            self->logger_.debug(
                "upstream_protocol_error",
                {{"upstream", self->config_.id}, {"code", error.code}, {"message", error.message}});
        }
    };

    std::shared_ptr<mcp::ITransport> transport;
    if (config_.launched()) {
        mcp::StdioProcessOptions process;
        process.command = config_.command.front();
        process.arguments.assign(config_.command.begin() + 1, config_.command.end());
        process.environment = child_environment(config_, env_);
        process.inherit_environment = false;
        process.working_directory = config_.cwd;
        process.stderr_mode =
            config_.log_stderr ? mcp::StderrMode::eCapture : mcp::StderrMode::eDiscard;
        if (config_.log_stderr) {
            process.on_stderr_line = [weak](std::string_view line) {
                if (auto self = weak.lock()) {
                    self->logger_.info("upstream_stderr",
                                       {{"upstream", self->config_.id},
                                        {"line", std::string(line.substr(0, g_MAX_STDERR_LINE))}});
                }
            };
        }
        std::weak_ptr<Session> weak_session = session;
        process.on_exit = [weak, weak_session, generation](const mcp::ProcessExit& exit) {
            auto self = weak.lock();
            auto owner = weak_session.lock();
            if (self && owner) {
                self->on_process_exit(owner, generation, exit.requested);
            }
        };
        process.max_message_bytes = global_.response_cap_bytes();
        process.own_process_tree = true;
        mcp::StdioRestartPolicy restart;
        restart.max_restarts = config_.max_restarts;
        // A launched server that exits while the gateway runs is not done: start it again.
        restart.restart_after_clean_exit = true;
        auto endpoint = mcp::Endpoint::stdio(std::move(process), restart);
        transport = endpoint.make_transport(executor_);
        running_children_.fetch_add(1);
        metrics_.child_started();
    } else {
        mcp::HttpEndpointOptions http;
        const std::size_t cap = global_.response_cap_bytes();
        const bool counts_exclusions = session->index == 0;
        // Calls spread over the sessions, so each session keeps open as many connections as its
        // share of the calls in flight to this upstream may use at once.
        const std::size_t idle = (limit_.limit() + sessions_.size() - 1) / sessions_.size();
        http.configure = [weak, cap, idle, counts_exclusions, tls = tls_, token = config_.bearer_token,
                          server_name = config_.tls ? config_.tls->server_name : std::string()](
                             mcp::HttpClientTransport& client_transport) {
            client_transport.set_max_message_bytes(cap);
            client_transport.set_max_idle_connections(idle);
            if (tls) {
                client_transport.set_tls(tls);
            }
            if (!server_name.empty()) {
                client_transport.set_server_name(server_name);
            }
            if (!token.empty()) {
                client_transport.set_bearer_token_provider([token] { return token; });
            }
            client_transport.set_warning_handler([weak, counts_exclusions](std::string_view warning) {
                if (auto self = weak.lock()) {
                    if (counts_exclusions) {
                        self->upstream_metrics_->catalog_excluded.fetch_add(1);
                    }
                    self->logger_.warn("upstream_warning", {{"upstream", self->config_.id},
                                                            {"warning", std::string(warning)}});
                }
            });
        };
        if (config_.oauth) {
            http.authenticator = [settings = oauth_settings(config_, tls_),
                                  store = tokens_](const mcp::Executor& executor) {
                return std::make_shared<mcp::auth::ClientCredentialsAuthenticator>(executor, store,
                                                                                   settings);
            };
        }
        transport = mcp::Endpoint::http(config_.url, std::move(http)).make_transport(executor_);
    }

    auto client = std::make_shared<mcp::Client>(std::move(transport), executor_, std::move(options));
    {
        // Stored at once, so close() reaches a session that is still connecting.
        std::scoped_lock lock(session->mutex);
        session->client = client;
    }
    if (closing_) {
        ++session->generation;
        client->close();
        throw mcp::McpError(mcp::constants::jsonrpc::g_CONNECTION_CLOSED, "the gateway is stopping");
    }
    client->on_notification("notifications/message", [weak](const nlohmann::json&) {
        if (auto self = weak.lock()) {
            self->metrics_.drop(DroppedKind::eLog);
        }
    });
    // Updates come here in both revisions: a 2026-07-28 stream's notifications reach these
    // callbacks too.
    client->on_notification("notifications/resources/updated", [weak](const nlohmann::json& params) {
        if (auto self = weak.lock()) {
            self->resource_updated(params);
        }
    });
    for (const char* method : {"notifications/tools/list_changed", "notifications/prompts/list_changed",
                               "notifications/resources/list_changed"}) {
        client->on_notification(method, [weak](const nlohmann::json&) {
            if (auto self = weak.lock()) {
                if (self->upstream_metrics_->catalog_stale.exchange(1) == 0) {
                    self->logger_.warn("upstream_catalog_stale", {{"upstream", self->config_.id}});
                }
            }
        });
    }
    return client;
}

void Upstream::on_process_exit(const std::shared_ptr<Session>& session, std::uint64_t generation,
                               bool requested) {
    running_children_.fetch_sub(1);
    metrics_.child_ended();
    if (closing_ || generation != session->generation.load()) {
        return;
    }
    if (!session->serving) {
        // The server ended while its session connected or read the catalog, so that start fails.
        // Closing the client now keeps the SDK from starting the server again unseen.
        ++session->generation;
        if (auto client = session->current()) {
            client->close();
        }
        return;
    }
    if (requested) {
        // The transport ended the process itself: the server wrote a message over the limit.
        metrics_.reject(Rejection::eTooLarge);
        logger_.warn("upstream_message_too_large",
                     {{"upstream", config_.id}, {"limit_bytes", global_.response_cap_bytes()}});
    }
    const std::size_t exits = ++session->exits;
    if (exits <= config_.max_restarts) {
        // The SDK starts the server again; the calls it was answering failed.
        running_children_.fetch_add(1);
        metrics_.child_started();
        upstream_metrics_->restarts.fetch_add(1);
        logger_.warn("upstream_restarted", {{"upstream", config_.id}, {"restart", exits}});
        if (session->index == 0) {
            {
                std::scoped_lock lock(subscriptions_mutex_);
                // The SDK sends a 2026-07-28 stream to the new process again; the
                // resources/subscribe requests of an earlier revision are gone with the old one.
                if (!modern_) {
                    applied_.clear();
                }
                announce_ = !subscribed_.empty();
            }
            request_sync();
        }
        return;
    }
    session->up = false;
    session->serving = false;
    update_up();
    logger_.warn("upstream_session_ended", {{"upstream", config_.id}, {"session", session->index}});
    schedule_rebuild(session);
}

mcp::Task<Catalog> Upstream::open_session(std::shared_ptr<Session> session, bool count_exclusions) {
    auto client = make_client(session);
    try {
        bool has_tools = false;
        bool has_prompts = false;
        bool has_resources = false;
        {
            // Held on the heap: a struct holding a std::string stays out of the coroutine frame.
            auto info = std::make_shared<mcp::Implementation>();
            info->name = "mcp-junction";
            info->version = g_VERSION;
            auto capabilities = std::make_shared<mcp::ClientCapabilities>();
            if (config_.oauth) {
                mcp::auth::declare_client_credentials_support(*capabilities);
            }
            const auto connected = co_await client->connect(*info, *capabilities);
            has_tools = connected.capabilities.tools.has_value();
            has_prompts = connected.capabilities.prompts.has_value();
            has_resources = connected.capabilities.resources.has_value();
            if (session->index == 0) {
                completes_ = connected.capabilities.completions.has_value();
                subscribes_ = connected.capabilities.resources.has_value() &&
                              connected.capabilities.resources->subscribe.value_or(false);
                modern_ = connected.era == mcp::ProtocolEra::eModern;
            }
        }
        CatalogLimits limits;
        limits.max_items = global_.max_catalog_items;
        limits.max_bytes = global_.max_catalog_bytes;
        limits.max_entry_bytes = global_.max_entry_bytes;
        limits.max_description_chars = global_.max_description_chars;
        auto builder =
            std::make_unique<CatalogBuilder>(config_.id, limits, count_exclusions ? &logger_ : nullptr);
        const std::size_t max_pages = global_.max_catalog_items + 1;
        if (has_tools) {
            co_await walk_list(client, "tools/list", "tools", builder.get(), &CatalogBuilder::add_tool,
                               max_pages);
        }
        if (has_prompts) {
            co_await walk_list(client, "prompts/list", "prompts", builder.get(),
                               &CatalogBuilder::add_prompt, max_pages);
        }
        if (has_resources) {
            co_await walk_list(client, "resources/list", "resources", builder.get(),
                               &CatalogBuilder::add_resource, max_pages);
            // A server that lists resources need not serve templates.
            try {
                co_await walk_list(client, "resources/templates/list", "resourceTemplates",
                                   builder.get(), &CatalogBuilder::add_resource_template, max_pages);
            } catch (const mcp::McpError& error) {
                if (error.code() != mcp::constants::jsonrpc::g_METHOD_NOT_FOUND) {
                    throw;
                }
            }
        }
        Catalog catalog = std::move(*builder).finish();
        if (closing_) {
            throw mcp::McpError(mcp::constants::jsonrpc::g_CONNECTION_CLOSED,
                                "the gateway is stopping");
        }
        session->serving = true;
        session->up = true;
        co_return catalog;
    } catch (...) {
        // Not this session's client any more: its process end is not a restart.
        ++session->generation;
        client->close();
        std::scoped_lock lock(session->mutex);
        if (session->client == client) {
            session->client.reset();
        }
        throw;
    }
}

mcp::Task<Catalog> Upstream::start() {
    Catalog first;
    try {
        first = co_await open_session(sessions_.front(), true);
        std::scoped_lock lock(fingerprint_mutex_);
        fingerprint_ = first.fingerprint();
    } catch (...) {
        for (const auto& session : sessions_) {
            session->up = false;
            session->serving = false;
            ++session->generation;
            if (auto client = session->current()) {
                client->close();
            }
            std::scoped_lock lock(session->mutex);
            session->client.reset();
        }
        update_up();
        throw;
    }
    opened_.store(1, std::memory_order_release);
    upstream_metrics_->catalog_items = first.items();
    upstream_metrics_->catalog_excluded.fetch_add(first.excluded);
    upstream_metrics_->catalog_trimmed.fetch_add(first.trimmed);
    update_up();
    request_sync();
    co_return first;
}

Upstream::Picked Upstream::pick() {
    const std::size_t count = opened_.load(std::memory_order_acquire);
    const std::size_t start = next_.fetch_add(1, std::memory_order_relaxed);
    Picked busy;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& session = sessions_[(start + i) % count];
        if (!session->up.load(std::memory_order_acquire)) {
            continue;
        }
        if (session->calls.load(std::memory_order_relaxed) == 0) {
            if (auto client = session->current()) {
                return {session, std::move(client)};
            }
        } else if (!busy.client) {
            if (auto client = session->current()) {
                busy = {session, std::move(client)};
            }
        }
    }
    // The call waits behind another one on its session.
    if (busy.client) {
        open_another();
    }
    return busy;
}

void Upstream::open_another() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    if (closing_ || opened_.load(std::memory_order_acquire) >= sessions_.size() ||
        now < next_open_.load(std::memory_order_relaxed) ||
        opening_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // Read again with the flag held: an opening that ended since may have opened the last one.
    const std::size_t index = opened_.load(std::memory_order_acquire);
    if (index >= sessions_.size()) {
        opening_.store(false, std::memory_order_release);
        return;
    }
    boost::asio::co_spawn(executor_.get(), open_more(sessions_[index]), boost::asio::detached);
}

mcp::Task<void> Upstream::open_more(std::shared_ptr<Session> session) {
    auto self = shared_from_this();
    bool opened = false;
    bool changed = false;
    try {
        Catalog catalog = co_await open_session(session, false);
        std::scoped_lock lock(fingerprint_mutex_);
        changed = catalog.fingerprint() != fingerprint_;
        opened = true;
    } catch (const std::exception& error) {
        if (!closing_) {
            logger_.warn(
                "upstream_session_open_failed",
                {{"upstream", config_.id}, {"session", session->index}, {"error", error.what()}});
        }
    }
    if (opened) {
        open_failures_ = 0;
        next_open_.store(0, std::memory_order_relaxed);
        if (changed && upstream_metrics_->catalog_stale.exchange(1) == 0) {
            logger_.warn("upstream_catalog_stale", {{"upstream", config_.id}});
        }
        opened_.fetch_add(1, std::memory_order_acq_rel);
        update_up();
    } else {
        const auto delay = restart_backoff(open_failures_++, global_.restart_backoff_initial,
                                           global_.restart_backoff_max, next_jitter());
        next_open_.store((std::chrono::steady_clock::now() + delay).time_since_epoch().count(),
                         std::memory_order_relaxed);
    }
    opening_.store(false, std::memory_order_release);
}

mcp::Task<nlohmann::json> Upstream::request(std::string_view method, nlohmann::json params,
                                            const mcp::RequestOptions& options) {
    Picked picked = pick();
    auto client = std::move(picked.client);
    if (!client) {
        throw mcp::McpError(mcp::constants::jsonrpc::g_CONNECTION_CLOSED,
                            "no session with the upstream is up");
    }
    const InFlightCall in_flight(picked.session->calls);
    std::optional<nlohmann::json> request_params(std::in_place, std::move(params));
    try {
        co_return co_await client->send_request(method, std::move(request_params), options);
    } catch (const mcp::McpError& error) {
        // A client whose read loop stopped stays closed: rebuild its session.
        if (error.code() == mcp::constants::jsonrpc::g_CONNECTION_CLOSED &&
            error.message() == g_CLOSED_MESSAGE && !closing_) {
            for (const auto& session : sessions_) {
                if (session->current() == client && session->up.exchange(false)) {
                    session->serving = false;
                    update_up();
                    schedule_rebuild(session);
                }
            }
        }
        throw;
    }
}

bool Upstream::available() const {
    if (!circuit_.allows_calls()) {
        return false;
    }
    return std::any_of(sessions_.begin(), sessions_.end(),
                       [](const auto& session) { return session->up.load(); });
}

void Upstream::record_call(bool reached) {
    if (config_.launched()) {
        return;
    }
    const bool was_closed = circuit_.allows_calls();
    if (reached) {
        circuit_.record_success();
    } else {
        circuit_.record_failure();
    }
    if (was_closed != circuit_.allows_calls()) {
        logger_.warn(circuit_.allows_calls() ? "upstream_circuit_closed" : "upstream_circuit_opened",
                     {{"upstream", config_.id}});
        update_up();
    }
}

void Upstream::update_up() { upstream_metrics_->up = available() ? 1 : 0; }

void Upstream::supervise() {
    if (config_.launched() || closing_) {
        return;
    }
    circuit_timer_ = std::make_shared<boost::asio::steady_timer>(executor_.get());
    boost::asio::co_spawn(executor_.get(), watch_circuit(), boost::asio::detached);
}

mcp::Task<void> Upstream::watch_circuit() {
    auto self = shared_from_this();
    auto timer = circuit_timer_;
    const auto interval = std::max(std::chrono::milliseconds(10), global_.circuit_open_time / 4);
    while (!closing_) {
        timer->expires_after(interval);
        boost::system::error_code ignored;
        co_await timer->async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
        if (closing_ || !circuit_.take_probe()) {
            continue;
        }
        bool reached = true;
        try {
            auto client = sessions_.front()->current();
            if (!client) {
                throw mcp::McpError(mcp::constants::jsonrpc::g_CONNECTION_CLOSED, "no session");
            }
            nlohmann::json params = nlohmann::json::object();
            co_await client->send_request("tools/list", params);
        } catch (const mcp::McpError& error) {
            // Any answer, an error one included, shows the upstream is back.
            reached = error.code() != mcp::constants::jsonrpc::g_CONNECTION_CLOSED &&
                      error.code() != mcp::constants::jsonrpc::g_REQUEST_TIMEOUT;
        } catch (const std::exception&) {
            reached = false;
        }
        if (reached) {
            circuit_.record_success();
            logger_.info("upstream_circuit_closed", {{"upstream", config_.id}});
        } else {
            circuit_.record_failure();
        }
        update_up();
    }
}

void Upstream::schedule_rebuild(std::shared_ptr<Session> session) {
    if (closing_) {
        return;
    }
    boost::asio::co_spawn(executor_.get(), rebuild(std::move(session)), boost::asio::detached);
}

mcp::Task<void> Upstream::rebuild(std::shared_ptr<Session> session) {
    auto self = shared_from_this();
    {
        // The ended client is closed here, outside its own callbacks.
        std::shared_ptr<mcp::Client> ended;
        {
            std::scoped_lock lock(session->mutex);
            ended = std::move(session->client);
        }
        ++session->generation;
        if (ended) {
            ended->close();
        }
    }
    if (!session->timer) {
        session->timer = std::make_shared<boost::asio::steady_timer>(executor_.get());
    }
    auto timer = session->timer;
    while (!closing_) {
        const auto delay = restart_backoff(session->rebuild_attempt++, global_.restart_backoff_initial,
                                           global_.restart_backoff_max, next_jitter());
        logger_.info(
            "upstream_rebuild_scheduled",
            {{"upstream", config_.id}, {"session", session->index}, {"delay_ms", delay.count()}});
        timer->expires_after(delay);
        boost::system::error_code ignored;
        co_await timer->async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
        if (closing_) {
            co_return;
        }
        bool rebuilt = false;
        bool changed = false;
        upstream_metrics_->restarts.fetch_add(1);
        try {
            Catalog catalog = co_await open_session(session, false);
            std::scoped_lock lock(fingerprint_mutex_);
            changed = catalog.fingerprint() != fingerprint_;
            rebuilt = true;
        } catch (const std::exception& error) {
            logger_.warn("upstream_rebuild_failed",
                         {{"upstream", config_.id}, {"error", error.what()}});
        }
        if (rebuilt) {
            session->rebuild_attempt = 0;
            if (changed && upstream_metrics_->catalog_stale.exchange(1) == 0) {
                logger_.warn("upstream_catalog_stale", {{"upstream", config_.id}});
            }
            logger_.info("upstream_rebuilt", {{"upstream", config_.id}, {"session", session->index}});
            update_up();
            if (session->index == 0) {
                {
                    std::scoped_lock lock(subscriptions_mutex_);
                    announce_ = !subscribed_.empty();
                }
                request_sync();
            }
            co_return;
        }
    }
}

void Upstream::close() {
    closing_ = true;
    if (circuit_timer_) {
        circuit_timer_->cancel();
    }
    {
        std::scoped_lock lock(subscriptions_mutex_);
        if (retry_timer_) {
            retry_timer_->cancel();
        }
    }
    for (const auto& session : sessions_) {
        session->up = false;
        if (session->timer) {
            session->timer->cancel();
        }
        if (auto client = session->current()) {
            client->close();
        }
    }
    update_up();
}

void Upstream::release() {
    for (const auto& session : sessions_) {
        std::scoped_lock lock(session->mutex);
        session->client.reset();
        session->timer.reset();
    }
    circuit_timer_.reset();
    std::scoped_lock lock(subscriptions_mutex_);
    // A stream's state shares the client's, so it goes with the clients.
    stream_.reset();
    retry_timer_.reset();
}

bool Upstream::subscribe(const std::string& uri) {
    {
        std::scoped_lock lock(subscriptions_mutex_);
        if (const auto found = subscribed_.find(uri); found != subscribed_.end()) {
            ++found->second;
            return true;
        }
        if (subscribed_.size() >= g_MAX_SUBSCRIBED_URIS) {
            return false;
        }
        subscribed_.emplace(uri, 1);
    }
    request_sync();
    return true;
}

void Upstream::unsubscribe(const std::string& uri) {
    {
        std::scoped_lock lock(subscriptions_mutex_);
        const auto found = subscribed_.find(uri);
        if (found == subscribed_.end() || --found->second > 0) {
            return;
        }
        subscribed_.erase(found);
    }
    request_sync();
}

void Upstream::resource_updated(const nlohmann::json& params) {
    const auto uri = params.find("uri");
    bool subscribed = false;
    if (uri != params.end() && uri->is_string()) {
        std::scoped_lock lock(subscriptions_mutex_);
        subscribed = subscribed_.contains(uri->get_ref<const std::string&>());
    }
    if (!subscribed || !on_updated_) {
        metrics_.drop(DroppedKind::eResourceUpdated);
        return;
    }
    on_updated_(uri->get<std::string>());
}

void Upstream::request_sync() {
    {
        std::scoped_lock lock(subscriptions_mutex_);
        if (syncing_ || closing_) {
            return;
        }
        syncing_ = true;
    }
    boost::asio::co_spawn(executor_.get(), sync_subscriptions(shared_from_this()),
                          boost::asio::detached);
}

namespace {

/// One round of Upstream::sync_subscriptions(), on the heap: it holds strings across awaits.
struct SyncRound {
    std::shared_ptr<mcp::Client> client;
    /// Every subscribed URI, sorted.
    std::vector<std::string> wanted;
    std::vector<std::string> added;
    std::vector<std::string> removed;
    bool modern = false;
    bool announce = false;
    mcp::RequestOptions options;
    mcp::SubscriptionFilter filter;
    std::optional<mcp::Subscription> opened;
    std::optional<mcp::Subscription> replaced;
};

const char* end_name(std::optional<mcp::SubscriptionEnd> end) {
    if (!end) {
        return "open";
    }
    switch (*end) {
        case mcp::SubscriptionEnd::eServerClosed:
            return "server_closed";
        case mcp::SubscriptionEnd::eCancelled:
            return "cancelled";
        case mcp::SubscriptionEnd::eDropped:
            return "dropped";
        case mcp::SubscriptionEnd::eFailed:
            break;
    }
    return "failed";
}

}  // namespace

mcp::Task<void> Upstream::sync_subscriptions(std::shared_ptr<Upstream> self) {
    for (;;) {
        auto round = std::make_shared<SyncRound>();
        {
            const auto& first = sessions_.front();
            if (first->up.load()) {
                round->client = first->current();
            }
            std::scoped_lock lock(subscriptions_mutex_);
            if (!round->client || closing_) {
                // The first session's rebuild syncs again.
                syncing_ = false;
                co_return;
            }
            if (applied_client_.lock() != round->client) {
                // A new client: what the one before was subscribed to ended with it.
                applied_.clear();
                stream_.reset();
                ++stream_serial_;
                applied_client_ = round->client;
            }
            for (const auto& [uri, count] : subscribed_) {
                round->wanted.push_back(uri);
            }
            std::set_difference(round->wanted.begin(), round->wanted.end(), applied_.begin(),
                                applied_.end(), std::back_inserter(round->added));
            std::set_difference(applied_.begin(), applied_.end(), round->wanted.begin(),
                                round->wanted.end(), std::back_inserter(round->removed));
            round->modern = modern_.load();
            round->announce = std::exchange(announce_, false);
            if (round->added.empty() && round->removed.empty() && !round->announce) {
                syncing_ = false;
                co_return;
            }
        }
        // A session that cannot take the request now, such as a launched server between two
        // processes, is asked again after a pause; a server's refusal stands until it restarts.
        bool retry = false;
        if (round->modern && (!round->added.empty() || !round->removed.empty())) {
            // A stream's filter is fixed: the new one opens before the old one closes, so no
            // update falls between them. Until a new one opens, the old one goes on.
            if (!round->wanted.empty()) {
                round->filter.resourceSubscriptions = round->wanted;
                try {
                    auto opened = co_await round->client->listen(round->filter, round->options);
                    round->opened = std::move(opened);
                } catch (const std::exception& error) {
                    retry = true;
                    logger_.warn("upstream_subscription_failed",
                                 {{"upstream", config_.id}, {"error", error.what()}});
                }
            }
            if (!retry) {
                std::uint64_t serial = 0;
                {
                    std::scoped_lock lock(subscriptions_mutex_);
                    if (applied_client_.lock() == round->client) {
                        round->replaced = std::exchange(stream_, round->opened);
                        serial = ++stream_serial_;
                        applied_ = std::set<std::string>(round->wanted.begin(), round->wanted.end());
                        retry_attempt_ = 0;
                    } else {
                        round->replaced = std::exchange(round->opened, std::nullopt);
                    }
                }
                if (round->replaced) {
                    co_await round->replaced->close();
                }
                if (round->opened) {
                    boost::asio::co_spawn(executor_.get(), watch_stream(self, *round->opened, serial),
                                          boost::asio::detached);
                }
            }
        } else if (!round->modern) {
            for (const auto& uri : round->added) {
                bool closed = false;
                try {
                    co_await round->client->subscribe_resource(uri, round->options);
                } catch (const std::exception& error) {
                    const auto* mcp_error = dynamic_cast<const mcp::McpError*>(&error);
                    closed = mcp_error != nullptr &&
                             mcp_error->code() == mcp::constants::jsonrpc::g_CONNECTION_CLOSED;
                    logger_.warn("upstream_subscription_failed",
                                 {{"upstream", config_.id}, {"uri", uri}, {"error", error.what()}});
                }
                if (closed) {
                    retry = true;
                    continue;
                }
                std::scoped_lock lock(subscriptions_mutex_);
                if (applied_client_.lock() == round->client) {
                    applied_.insert(uri);
                }
            }
            for (const auto& uri : round->removed) {
                try {
                    co_await round->client->unsubscribe_resource(uri, round->options);
                } catch (const std::exception& error) {
                    logger_.debug("upstream_unsubscribe_failed",
                                  {{"upstream", config_.id}, {"uri", uri}, {"error", error.what()}});
                }
                std::scoped_lock lock(subscriptions_mutex_);
                if (applied_client_.lock() == round->client) {
                    applied_.erase(uri);
                }
            }
        }
        if (round->announce && on_updated_) {
            for (const auto& uri : round->wanted) {
                on_updated_(uri);
            }
        }
        if (retry) {
            {
                std::scoped_lock lock(subscriptions_mutex_);
                syncing_ = false;
            }
            retry_subscriptions();
            co_return;
        }
        std::scoped_lock lock(subscriptions_mutex_);
        retry_attempt_ = 0;
    }
}

mcp::Task<void> Upstream::watch_stream([[maybe_unused]] std::shared_ptr<Upstream> self,
                                       mcp::Subscription stream, std::uint64_t serial) {
    // The updates reach resource_updated() through the client's notification callback; this
    // only empties the stream's own queue and sees its end.
    for (;;) {
        auto event = co_await stream.next();
        if (!event) {
            break;
        }
    }
    const auto end = stream.end_reason();
    if (closing_ || end == mcp::SubscriptionEnd::eCancelled) {
        co_return;
    }
    {
        std::scoped_lock lock(subscriptions_mutex_);
        if (serial != stream_serial_) {
            co_return;
        }
        stream_.reset();
        applied_.clear();
    }
    logger_.warn("upstream_subscription_ended", {{"upstream", config_.id}, {"reason", end_name(end)}});
    retry_subscriptions();
}

void Upstream::retry_subscriptions() {
    std::weak_ptr<Upstream> weak = weak_from_this();
    // The lock also keeps two callers from setting the timer at once.
    std::scoped_lock lock(subscriptions_mutex_);
    if (closing_) {
        return;
    }
    if (!retry_timer_) {
        retry_timer_ = std::make_shared<boost::asio::steady_timer>(executor_.get());
    }
    // A wait still pending ends with operation_aborted, and this one takes its place.
    retry_timer_->expires_after(restart_backoff(retry_attempt_++, global_.restart_backoff_initial,
                                                global_.restart_backoff_max, next_jitter()));
    retry_timer_->async_wait([weak](const boost::system::error_code& error) {
        auto self = weak.lock();
        if (error || !self) {
            return;
        }
        self->request_sync();
    });
}

}  // namespace junction
