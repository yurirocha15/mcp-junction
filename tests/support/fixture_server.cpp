#include "fixture_server.hpp"

#include <mcp/core/async.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/protocol/completion.hpp>
#include <mcp/protocol/elicitation.hpp>
#include <mcp/protocol/sampling.hpp>
#include <mcp/server/http_run_options.hpp>
#include <mcp/server/request_error.hpp>
#include <mcp/transport/http_session_manager.hpp>
#include <mcp/transport/tls.hpp>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <variant>
#include <vector>

extern char** environ;  // NOLINT(readability-redundant-declaration)

namespace junction::test {

namespace {

nlohmann::json text_result(const std::string& text) {
    nlohmann::json content = nlohmann::json::array();
    content.push_back({{"type", "text"}, {"text", text}});
    return {{"content", std::move(content)}};
}

mcp::Tool make_tool(const std::string& name, nlohmann::json properties,
                    nlohmann::json required = nullptr) {
    nlohmann::json tool = {
        {"name", name},
        {"description", "fixture tool " + name},
        {"inputSchema", {{"type", "object"}, {"properties", std::move(properties)}}}};
    if (!required.is_null()) {
        tool["inputSchema"]["required"] = std::move(required);
    }
    return tool.get<mcp::Tool>();
}

std::string environment_names() {
    std::vector<std::string> names;
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
        const std::string text(*entry);
        names.push_back(text.substr(0, text.find('=')));
    }
    std::sort(names.begin(), names.end());
    std::string joined;
    for (const auto& name : names) {
        joined += name + "\n";
    }
    return joined;
}

}  // namespace

void add_fixture_features(mcp::Server& server, std::shared_ptr<FixtureState> state,
                          const FixtureOptions& options) {
    server.add_raw_tool(
        make_tool("echo", {{"text", {{"type", "string"}}}}),
        [state](mcp::Context&, const nlohmann::json& args) -> mcp::Task<nlohmann::json> {
            state->echoes.fetch_add(1);
            co_return text_result(args.value("text", std::string()));
        });
    server.add_raw_tool(make_tool("blob", {{"bytes", {{"type", "integer"}}}}),
                        [](mcp::Context&, const nlohmann::json& args) -> mcp::Task<nlohmann::json> {
                            const auto bytes = args.value("bytes", std::size_t{0});
                            co_return text_result(std::string(bytes, 'x'));
                        });
    server.add_raw_tool(
        make_tool("slow", {{"ms", {{"type", "integer"}}}}),
        [state](mcp::Context& context, const nlohmann::json& args) -> mcp::Task<nlohmann::json> {
            const auto ms = args.value("ms", std::int64_t{100});
            state->slow_started.fetch_add(1);
            auto executor = co_await boost::asio::this_coro::executor;
            boost::asio::steady_timer timer(executor);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            // Waits in short steps, so a cancelled call ends early.
            while (std::chrono::steady_clock::now() < deadline) {
                if (context.is_cancelled()) {
                    state->slow_cancelled.fetch_add(1);
                    co_return text_result("cancelled");
                }
                timer.expires_after(std::min<std::chrono::steady_clock::duration>(
                    std::chrono::milliseconds(10), deadline - std::chrono::steady_clock::now()));
                co_await timer.async_wait(boost::asio::use_awaitable);
            }
            co_return text_result("done");
        });
    server.add_raw_tool(
        make_tool("progress", {{"steps", {{"type", "integer"}}}}),
        [state](mcp::Context& context, const nlohmann::json& args) -> mcp::Task<nlohmann::json> {
            const auto steps = args.value("steps", std::int64_t{3});
            state->progress_calls.fetch_add(1);
            if (context.progress_token()) {
                state->progress_tokens.fetch_add(1);
            }
            auto executor = co_await boost::asio::this_coro::executor;
            boost::asio::steady_timer timer(executor);
            for (std::int64_t step = 1; step <= steps; ++step) {
                auto message =
                    std::make_shared<std::optional<std::string>>("step " + std::to_string(step));
                co_await context.report_progress(static_cast<double>(step), static_cast<double>(steps),
                                                 *message);
                timer.expires_after(std::chrono::milliseconds(10));
                co_await timer.async_wait(boost::asio::use_awaitable);
            }
            co_return text_result("done");
        });
    const std::string count_file = options.count_file;
    server.add_raw_tool(
        make_tool("count", nlohmann::json::object()),
        [state, count_file](mcp::Context&, const nlohmann::json&) -> mcp::Task<nlohmann::json> {
            const auto value = state->counted.fetch_add(1) + 1;
            if (!count_file.empty()) {
                std::ofstream out(count_file, std::ios::app);
                out << value << "\n";
            }
            co_return text_result(std::to_string(value));
        });
    server.add_raw_tool(make_tool("env", nlohmann::json::object()),
                        [](mcp::Context&, const nlohmann::json&) -> mcp::Task<nlohmann::json> {
                            co_return text_result(environment_names());
                        });
    server.add_raw_tool(make_tool("crash", nlohmann::json::object()),
                        [](mcp::Context&, const nlohmann::json&) -> mcp::Task<nlohmann::json> {
                            std::_Exit(3);
                            co_return text_result("unreachable");
                        });
    server.add_raw_tool(
        make_tool("ask", {{"kind", {{"type", "string"}}}}),
        [](mcp::Context& ctx, const nlohmann::json& args) -> mcp::Task<nlohmann::json> {
            const bool elicit = args.value("kind", std::string()) == "elicit";
            const bool sample = args.value("kind", std::string()) == "sample";
            nlohmann::json answer;
            if (elicit) {
                nlohmann::json request = {
                    {"mode", "form"},
                    {"message", "Your name?"},
                    {"requestedSchema",
                     {{"type", "object"}, {"properties", {{"name", {{"type", "string"}}}}}}}};
                // Held on the heap: a struct holding a std::string stays out of the coroutine frame.
                auto params =
                    std::make_shared<mcp::ElicitRequestParams>(request.get<mcp::ElicitRequestParams>());
                answer = co_await ctx.elicit(*params);
            } else if (sample) {
                nlohmann::json request = {
                    {"messages", {{{"role", "user"}, {"content", {{"type", "text"}, {"text", "hi"}}}}}},
                    {"maxTokens", 10}};
                auto params = std::make_shared<mcp::CreateMessageRequestParams>(
                    request.get<mcp::CreateMessageRequestParams>());
                answer = co_await ctx.sample_llm(*params);
            } else {
                answer = co_await ctx.request_roots();
            }
            co_return text_result("answered: " + answer.dump());
        });
    server.add_raw_tool(make_tool("log", nlohmann::json::object()),
                        [](mcp::Context& ctx, const nlohmann::json&) -> mcp::Task<nlohmann::json> {
                            co_await ctx.log_info("fixture log line");
                            co_return text_result("logged");
                        });
    server.add_raw_tool(make_tool("sentinel", nlohmann::json::object()),
                        [](mcp::Context&, const nlohmann::json&) -> mcp::Task<nlohmann::json> {
                            nlohmann::json result = text_result("sentinel");
                            result["ttlMs"] = 987654;
                            result["cacheScope"] = "public";
                            result["_meta"] = {{"io.modelcontextprotocol/serverInfo",
                                                {{"name", "sentinel-upstream"}, {"version", "9.9.9"}}},
                                               {"fixture/keep", "kept"}};
                            co_return result;
                        });
    {
        nlohmann::json tool = {
            {"name", "structured"},
            {"description", "a tool with an output schema"},
            {"inputSchema", {{"type", "object"}}},
            {"outputSchema", {{"type", "object"}, {"properties", {{"value", {{"type", "integer"}}}}}}}};
        server.add_raw_tool(tool.get<mcp::Tool>(),
                            [](mcp::Context&, const nlohmann::json&) -> mcp::Task<nlohmann::json> {
                                nlohmann::json result = text_result("{\"value\":42}");
                                result["structuredContent"] = {{"value", 42}};
                                co_return result;
                            });
    }
    server.add_raw_tool(
        make_tool("annotated",
                  {{"region", {{"type", "string"}, {"x-mcp-header", "Region"}}},
                   {"text", {{"type", "string"}}}},
                  {"region"}),
        [state](mcp::Context&, const nlohmann::json& args) -> mcp::Task<nlohmann::json> {
            state->annotated.fetch_add(1);
            co_return text_result("region=" + args.value("region", std::string()));
        });
    server.add_raw_tool(make_tool("notify_changed", nlohmann::json::object()),
                        [&server](mcp::Context&, const nlohmann::json&) -> mcp::Task<nlohmann::json> {
                            co_await server.notify_tools_list_changed();
                            co_return text_result("notified");
                        });
    server.add_raw_tool(
        make_tool("touch", {{"uri", {{"type", "string"}}}}),
        [&server](mcp::Context&, const nlohmann::json& args) -> mcp::Task<nlohmann::json> {
            const auto uri = std::make_shared<const std::string>(args.value("uri", std::string()));
            co_await server.notify_resource_updated(*uri);
            co_return text_result("touched");
        });
    server.add_raw_tool(make_tool("say_env", {{"name", {{"type", "string"}}}}),
                        [](mcp::Context&, const nlohmann::json& args) -> mcp::Task<nlohmann::json> {
                            const char* value = std::getenv(args.value("name", std::string()).c_str());
                            std::fprintf(stderr, "value=%s\n", value == nullptr ? "(unset)" : value);
                            std::fflush(stderr);
                            co_return text_result("said");
                        });
    for (std::size_t i = 0; i < options.extra_tools; ++i) {
        const std::string name = "t" + std::to_string(i);
        server.add_raw_tool(make_tool(name, nlohmann::json::object()),
                            [name](mcp::Context&, const nlohmann::json&) -> mcp::Task<nlohmann::json> {
                                co_return text_result(name);
                            });
    }
    if (!options.prompts_and_resources) {
        return;
    }
    if (options.completions) {
        server.set_completion_provider(
            [state](const mcp::CompleteParams& params) -> mcp::Task<mcp::CompleteResult> {
                state->completions.fetch_add(1);
                mcp::CompleteResult result;
                const auto* prompt = std::get_if<mcp::PromptReference>(&params.ref);
                const auto* item = std::get_if<mcp::ResourceTemplateReference>(&params.ref);
                std::vector<const char*> candidates;
                if (prompt != nullptr && prompt->name == "greet" && params.argument.name != "name") {
                    throw mcp::RequestError(mcp::constants::jsonrpc::g_INVALID_PARAMS,
                                            "greet has no argument " + params.argument.name);
                }
                if (prompt != nullptr && prompt->name == "greet") {
                    candidates = {"albert", "alice", "bob"};
                } else if (item != nullptr && item->uri == "fixture://item/{id}" &&
                           params.argument.name == "id") {
                    candidates = {"one", "two", "three"};
                }
                for (const char* candidate : candidates) {
                    if (std::string_view(candidate).rfind(params.argument.value, 0) == 0) {
                        result.completion.values.emplace_back(candidate);
                    }
                }
                if (!candidates.empty()) {
                    result.completion.total =
                        static_cast<std::int64_t>(result.completion.values.size());
                }
                co_return result;
            });
    }
    {
        nlohmann::json prompt = {{"name", "greet"},
                                 {"description", "greets someone"},
                                 {"arguments", {{{"name", "name"}, {"required", true}}}}};
        server.add_prompt<nlohmann::json, nlohmann::json>(
            prompt.get<mcp::Prompt>(),
            [](mcp::Context&, nlohmann::json params) -> mcp::Task<nlohmann::json> {
                const std::string name =
                    params.value("arguments", nlohmann::json::object()).value("name", "nobody");
                if (name.empty()) {
                    throw mcp::RequestError(mcp::constants::jsonrpc::g_INVALID_PARAMS,
                                            "the name argument must not be empty");
                }
                nlohmann::json messages = nlohmann::json::array();
                messages.push_back(
                    {{"role", "user"}, {"content", {{"type", "text"}, {"text", "Hello, " + name}}}});
                co_return nlohmann::json{{"messages", std::move(messages)}};
            });
        nlohmann::json broken = {{"name", "broken"}, {"description", "always fails"}};
        server.add_prompt<nlohmann::json, nlohmann::json>(
            broken.get<mcp::Prompt>(), [](mcp::Context&, nlohmann::json) -> mcp::Task<nlohmann::json> {
                throw std::runtime_error("the broken prompt failed");
                co_return nlohmann::json::object();
            });
    }
    {
        nlohmann::json readme = {
            {"uri", "fixture://doc/readme"}, {"name", "readme"}, {"mimeType", "text/plain"}};
        server.add_resource<nlohmann::json, nlohmann::json>(
            readme.get<mcp::Resource>(),
            [state](mcp::Context&, nlohmann::json) -> mcp::Task<nlohmann::json> {
                state->reads.fetch_add(1);
                nlohmann::json contents = nlohmann::json::array();
                contents.push_back({{"uri", "fixture://doc/readme"},
                                    {"mimeType", "text/plain"},
                                    {"text", "readme text"}});
                co_return nlohmann::json{{"contents", std::move(contents)}};
            });
        nlohmann::json parts = {{"uri", "fixture://doc/parts"}, {"name", "parts"}};
        server.add_resource<nlohmann::json, nlohmann::json>(
            parts.get<mcp::Resource>(),
            [state](mcp::Context&, nlohmann::json) -> mcp::Task<nlohmann::json> {
                state->reads.fetch_add(1);
                nlohmann::json contents = nlohmann::json::array();
                contents.push_back({{"uri", "fixture://doc/parts#1"}, {"text", "one"}});
                contents.push_back({{"uri", "fixture://doc/parts#2"}, {"text", "two"}});
                co_return nlohmann::json{{"contents", std::move(contents)}};
            });
        nlohmann::json gone = {{"uri", "fixture://doc/gone"}, {"name", "gone"}};
        server.add_resource<nlohmann::json, nlohmann::json>(
            gone.get<mcp::Resource>(), [](mcp::Context&, nlohmann::json) -> mcp::Task<nlohmann::json> {
                throw mcp::RequestError(mcp::constants::jsonrpc::g_RESOURCE_NOT_FOUND,
                                        "the document is gone",
                                        nlohmann::json{{"uri", "fixture://doc/gone"}});
                co_return nlohmann::json::object();
            });
        nlohmann::json broken = {{"uri", "fixture://doc/broken"}, {"name", "broken"}};
        server.add_resource<nlohmann::json, nlohmann::json>(
            broken.get<mcp::Resource>(),
            [](mcp::Context&, nlohmann::json) -> mcp::Task<nlohmann::json> {
                throw std::runtime_error("the broken resource failed");
                co_return nlohmann::json::object();
            });
        nlohmann::json item = {
            {"uriTemplate", "fixture://item/{id}"}, {"name", "item"}, {"mimeType", "text/plain"}};
        server.add_resource_template<nlohmann::json, nlohmann::json>(
            item.get<mcp::ResourceTemplate>(),
            [state](mcp::Context&, nlohmann::json params) -> mcp::Task<nlohmann::json> {
                state->reads.fetch_add(1);
                const std::string uri = params.value("uri", std::string());
                nlohmann::json contents = nlohmann::json::array();
                contents.push_back(
                    {{"uri", uri},
                     {"text", "item " + uri.substr(std::string("fixture://item/").size())}});
                co_return nlohmann::json{{"contents", std::move(contents)}};
            });
    }
    if (options.subscriptions) {
        server.capabilities().resources->subscribe = true;
        server.on_subscribe(
            [state](const mcp::Context&, std::string_view) { state->subscribed.fetch_add(1); });
        server.on_unsubscribe(
            [state](const mcp::Context&, std::string_view) { state->unsubscribed.fetch_add(1); });
        server.on_listen([state](const mcp::ListenEvent& event) {
            if (event.resource_uris.empty()) {
                return;
            }
            if (event.kind == mcp::ListenEventKind::eOpened) {
                state->streams_opened.fetch_add(1);
            } else {
                state->streams_closed.fetch_add(1);
            }
        });
    }
}

HttpFixture::HttpFixture(FixtureOptions options)
    : state_(std::make_shared<FixtureState>()),
      server_(std::make_unique<mcp::Server>("fixture", "1.0.0")),
      tls_(!options.tls_certificate.empty()) {
    add_fixture_features(*server_, state_, options);
    mcp::ServerProtocolPolicy policy;
    policy.serve_modern = options.modern;
    policy.serve_legacy = options.legacy;
    server_->set_protocol_policy(policy);
    thread_ = std::thread([this, options] {
        mcp::HttpRunOptions run;
        run.configure = [this, options](mcp::StreamableHttpSessionManager& manager) {
            manager_ = &manager;
            if (tls_) {
                mcp::TlsServerOptions tls;
                tls.certificate_chain_file = options.tls_certificate;
                tls.private_key_file = options.tls_key;
                if (!options.tls_client_ca.empty()) {
                    tls.client_auth = mcp::TlsServerOptions::ClientAuth::eRequired;
                    tls.client_ca_files = {options.tls_client_ca};
                }
                manager.set_tls(tls);
            }
            if (!options.bearer_token.empty()) {
                manager.set_bearer_token_validator(
                    [token = options.bearer_token](std::string_view sent) { return sent == token; });
            }
            if (!options.authorization_server.empty()) {
                mcp::ProtectedResourceMetadataConfig metadata;
                metadata.resource = std::string(tls_ ? "https" : "http") +
                                    "://127.0.0.1:" + std::to_string(options.port) + "/mcp";
                metadata.authorization_servers = {options.authorization_server};
                manager.set_protected_resource_metadata(std::move(metadata));
            }
        };
        run.shutdown_timeout = std::chrono::seconds(5);
        server_->run_http("127.0.0.1", options.port, run);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((port_ = server_->bound_port()) == 0) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error("the HTTP fixture did not start");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

HttpFixture::~HttpFixture() { stop(); }

void HttpFixture::stop() {
    if (thread_.joinable()) {
        server_->stop();
        thread_.join();
    }
}

std::size_t HttpFixture::session_count() const {
    auto* manager = manager_.load();
    return manager == nullptr ? 0 : manager->session_count();
}

std::uint64_t HttpFixture::header_mismatch_rejections() const {
    auto* manager = manager_.load();
    return manager == nullptr ? 0 : manager->header_mismatch_rejections();
}

}  // namespace junction::test
