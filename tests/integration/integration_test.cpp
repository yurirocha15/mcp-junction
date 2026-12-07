#include "test_helpers.hpp"

#include <mcp/client/cancellation_token.hpp>
#include <mcp/client/error.hpp>
#include <mcp/client/request_options.hpp>
#include <mcp/client/subscription.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/protocol/completion.hpp>
#include <mcp/protocol/elicitation.hpp>
#include <mcp/protocol/roots.hpp>
#include <mcp/protocol/sampling.hpp>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace junction::test {
namespace {

constexpr std::size_t g_FIXTURE_TOOLS = 15;  // echo ... progress, without t0...

TEST(StaticCatalogPaging, WalksThousandEntriesOnce) {
    FixtureOptions options;
    options.extra_tools = 1000;
    HttpFixture upstream(options);
    GatewayRunner runner(test_config({{"big", http_upstream(upstream.url(), "modern")}}));
    for (const bool modern : {true, false}) {
        auto client = connect_client(runner.url(), modern);
        std::size_t pages = 0;
        const auto names = all_tool_names(*client, &pages);
        const std::set<std::string> unique(names.begin(), names.end());
        EXPECT_EQ(names.size(), 1000 + g_FIXTURE_TOOLS) << "modern=" << modern;
        EXPECT_EQ(unique.size(), names.size()) << "a tool was listed twice";
        EXPECT_GE(pages, 11U) << "100 entries per page";
        EXPECT_TRUE(unique.contains("big__t999"));
        EXPECT_TRUE(unique.contains("big__echo"));
    }
}

TEST(CatalogBuilder, SkipsBadEntriesAndCountsThem) {
    ScriptedUpstream upstream;
    const nlohmann::json schema = {{"type", "object"}};
    nlohmann::json tools = nlohmann::json::array();
    tools.push_back({{"name", "echo"}, {"inputSchema", schema}});
    tools.push_back({{"name", "bad name!"}, {"inputSchema", schema}});
    tools.push_back({{"name", std::string(126, 'n')}, {"inputSchema", schema}});
    tools.push_back(
        {{"name", "huge"}, {"description", std::string(70 * 1024, 'd')}, {"inputSchema", schema}});
    tools.push_back({{"name", "schemaless"}, {"inputSchema", "not a schema"}});
    tools.push_back({{"description", "no name"}, {"inputSchema", schema}});
    tools.push_back({{"name", "echo"}, {"inputSchema", schema}});
    tools.push_back({{"name", "array_input"}, {"inputSchema", {{"type", "array"}}}});
    tools.push_back(
        {{"name", "bad_header"},
         {"inputSchema",
          {{"type", "object"}, {"properties", {{"o", {{"type", "object"}, {"x-mcp-header", "O"}}}}}}}});
    tools.push_back(
        {{"name", "long_text"}, {"description", std::string(3000, 'w')}, {"inputSchema", schema}});
    upstream.set_tools(tools);

    GatewayRunner runner(test_config({{"s", http_upstream(upstream.url(), "modern")}}));
    auto client = connect_client(runner.url(), true);
    const auto names = all_tool_names(*client);
    EXPECT_EQ(std::set<std::string>(names.begin(), names.end()),
              (std::set<std::string>{"s__echo", "s__long_text"}));
    const auto text = metrics_text(runner);
    EXPECT_EQ(metric_value(text, "junction_catalog_excluded_total{upstream=\"s\"}"), 8.0) << text;
    EXPECT_EQ(metric_value(text, "junction_catalog_trimmed_total{upstream=\"s\"}"), 1.0);
    EXPECT_EQ(metric_value(text, "junction_catalog_items{upstream=\"s\"}"), 2.0);
    for (const char* reason : {"name cannot be listed", "larger than limits.max_entry_bytes",
                               "input schema is not an object", "malformed entry", "listed twice"}) {
        EXPECT_TRUE(runner.logged(reason)) << reason;
    }
}

TEST(CatalogCaps, OverCapUpstreamFailsReadiness) {
    {
        ScriptedUpstream upstream;
        nlohmann::json tools = nlohmann::json::array();
        for (int i = 0; i < 5001; ++i) {
            tools.push_back({{"name", "t" + std::to_string(i)}, {"inputSchema", {{"type", "object"}}}});
        }
        upstream.set_tools(tools);
        GatewayRunner runner(test_config({{"many", http_upstream(upstream.url(), "modern")}}), false);
        EXPECT_TRUE(GatewayRunner::wait_for([&] { return upstream.requests("tools/list") >= 3; }))
            << "the start is retried";
        EXPECT_FALSE(runner.gateway().ready());
        EXPECT_TRUE(runner.logged("max_catalog_items"));
        const auto ready = http_request(runner.admin_port(), "GET", "/readyz");
        EXPECT_EQ(ready.status, 503U);
        EXPECT_FALSE(nlohmann::json::parse(ready.body)["upstreams"]["many"]["listed"].get<bool>());
    }
    {
        // 140 entries of about 60 KiB each, 40 to a page: each page is under the message limit and
        // each entry under the entry limit, but together they are over 8 MiB.
        nlohmann::json tools = nlohmann::json::array();
        for (int i = 0; i < 140; ++i) {
            tools.push_back({{"name", "t" + std::to_string(i)},
                             {"description", std::string(60 * 1024, 'd')},
                             {"inputSchema", {{"type", "object"}}}});
        }
        ScriptedUpstream upstream(
            [tools](const nlohmann::json& message) -> std::optional<ScriptedReply> {
                if (message.value("method", "") != "tools/list") {
                    return std::nullopt;
                }
                const auto params = message.value("params", nlohmann::json::object());
                const std::size_t start = std::stoul(params.value("cursor", std::string("0")));
                nlohmann::json page = {{"tools", nlohmann::json::array()}};
                for (std::size_t i = start; i < std::min(start + 40, tools.size()); ++i) {
                    page["tools"].push_back(tools[i]);
                }
                if (start + 40 < tools.size()) {
                    page["nextCursor"] = std::to_string(start + 40);
                }
                return ScriptedUpstream::result(message, page);
            });
        GatewayRunner runner(test_config({{"wide", http_upstream(upstream.url(), "modern")}}), false);
        EXPECT_TRUE(GatewayRunner::wait_for([&] { return runner.logged("max_catalog_bytes"); }));
        EXPECT_FALSE(runner.gateway().ready());
    }
    {
        ScriptedUpstream upstream;
        nlohmann::json tools = nlohmann::json::array();
        tools.push_back({{"name", "wordy"},
                         {"description", std::string(2049, 'w')},
                         {"inputSchema", {{"type", "object"}}}});
        upstream.set_tools(tools);
        GatewayRunner runner(test_config({{"cut", http_upstream(upstream.url(), "modern")}}));
        auto client = connect_client(runner.url(), true);
        const auto listed = client->sync().list_tools();
        ASSERT_EQ(listed.tools.size(), 1U);
        EXPECT_EQ(listed.tools[0].description.value_or("").size(), 2048U);
        EXPECT_EQ(
            metric_value(metrics_text(runner), "junction_catalog_trimmed_total{upstream=\"cut\"}"),
            1.0);
    }
}

namespace {

/// Holds the tools/call requests of a ScriptedUpstream until it opens.
struct CallGate {
    std::mutex mutex;
    std::condition_variable changed;
    bool open = true;

    void set(bool value) {
        {
            std::scoped_lock lock(mutex);
            open = value;
        }
        changed.notify_all();
    }

    std::optional<ScriptedReply> answer(const nlohmann::json& message) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::seconds(30), [&] { return open; });
        return ScriptedUpstream::result(
            message, {{"content", nlohmann::json::array({{{"type", "text"}, {"text", "done"}}})}});
    }
};

/// Calls s__echo through the gateway at @p url on threads of their own, one client each.
class HeldCalls {
   public:
    explicit HeldCalls(std::string url) : url_(std::move(url)) {}
    HeldCalls(const HeldCalls&) = delete;
    HeldCalls& operator=(const HeldCalls&) = delete;
    ~HeldCalls() { join(); }

    void start() {
        threads_.emplace_back([this] {
            auto client = connect_client(url_, true);
            const auto outcome = call_tool(*client, "s__echo");
            if (!outcome.threw && !outcome.is_error && outcome.text == "done") {
                succeeded_.fetch_add(1);
            }
        });
    }

    void join() {
        for (auto& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    [[nodiscard]] std::size_t started() const { return threads_.size(); }
    [[nodiscard]] std::size_t succeeded() const { return succeeded_.load(); }

   private:
    std::string url_;
    std::vector<std::thread> threads_;
    std::atomic<std::size_t> succeeded_{0};
};

}  // namespace

TEST(UpstreamSessions, OpenWhenEveryOpenOneHasACallInFlight) {
    auto gate = std::make_shared<CallGate>();
    ScriptedUpstream upstream([gate](const nlohmann::json& message) -> std::optional<ScriptedReply> {
        if (message.value("method", "") == "tools/call") {
            return gate->answer(message);
        }
        return std::nullopt;
    });
    GatewayRunner runner(test_config({{"s", http_upstream(upstream.url(), "modern")}}));
    EXPECT_EQ(upstream.requests("server/discover"), 1U) << "one session opens at start";
    EXPECT_EQ(upstream.requests("tools/list"), 1U);

    // Calls one after another never find their session busy.
    auto client = connect_client(runner.url(), true);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(call_tool(*client, "s__echo").text, "done");
    }
    EXPECT_EQ(upstream.requests("server/discover"), 1U);

    // Calls held by the server keep sessions busy, so each next call opens another, up to the 8 of
    // clients_per_upstream, and each new session reads the catalog first.
    gate->set(false);
    HeldCalls held(runner.url());
    const auto settle = [&] {
        EXPECT_TRUE(GatewayRunner::wait_for(
            [&] { return upstream.requests("tools/call") == 5 + held.started(); }));
        EXPECT_TRUE(GatewayRunner::wait_for(
            [&] { return upstream.requests("tools/list") == upstream.requests("server/discover"); }));
    };
    while (upstream.requests("server/discover") < 8 && held.started() < 40) {
        held.start();
        settle();
    }
    EXPECT_EQ(upstream.requests("server/discover"), 8U);
    for (int i = 0; i < 6; ++i) {
        held.start();
        settle();
    }
    EXPECT_EQ(upstream.requests("server/discover"), 8U) << "no more than clients_per_upstream";
    EXPECT_EQ(upstream.requests("tools/list"), 8U);
    EXPECT_EQ(metric_value(metrics_text(runner), "junction_catalog_stale{upstream=\"s\"}"), 0.0);

    gate->set(true);
    held.join();
    EXPECT_EQ(held.succeeded(), held.started());
}

TEST(UpstreamSessions, ASessionListingOtherEntriesMarksTheCatalogStale) {
    auto gate = std::make_shared<CallGate>();
    auto lists = std::make_shared<std::atomic<int>>(0);
    ScriptedUpstream upstream([gate,
                               lists](const nlohmann::json& message) -> std::optional<ScriptedReply> {
        const std::string method = message.value("method", "");
        if (method == "tools/call") {
            return gate->answer(message);
        }
        if (method == "tools/list" && ++*lists == 2) {
            const nlohmann::json echo = {{"name", "echo"}, {"inputSchema", {{"type", "object"}}}};
            const nlohmann::json other = {{"name", "other"}, {"inputSchema", {{"type", "object"}}}};
            return ScriptedUpstream::result(message, {{"tools", nlohmann::json::array({echo, other})}});
        }
        return std::nullopt;
    });
    upstream.set_tools(
        nlohmann::json::array({{{"name", "echo"}, {"inputSchema", {{"type", "object"}}}}}));
    GatewayRunner runner(test_config({{"s", http_upstream(upstream.url(), "modern")}}));
    gate->set(false);
    HeldCalls held(runner.url());
    held.start();
    EXPECT_TRUE(GatewayRunner::wait_for([&] { return upstream.requests("tools/call") == 1; }));
    held.start();
    EXPECT_TRUE(GatewayRunner::wait_for([&] {
        return metric_value(metrics_text(runner), "junction_catalog_stale{upstream=\"s\"}") == 1.0;
    }));
    EXPECT_TRUE(runner.logged("upstream_catalog_stale"));
    EXPECT_TRUE(runner.gateway().ready());

    gate->set(true);
    held.join();
    EXPECT_EQ(held.succeeded(), 2U);
    auto client = connect_client(runner.url(), true);
    EXPECT_EQ(call_tool(*client, "s__echo").text, "done") << "calls go on";
}

TEST(MirroredArguments, CallsAfterStartAndAfterRestart) {
    FixtureOptions modern_only;
    modern_only.legacy = false;
    HttpFixture modern(modern_only);
    FixtureOptions legacy_only;
    legacy_only.modern = false;
    HttpFixture legacy(legacy_only);
    const auto count_file = test_dir() + "/count";
    std::filesystem::remove(count_file);
    GatewayRunner runner(test_config(
        {{"web", http_upstream(modern.url(), "modern")},
         {"old", http_upstream(legacy.url(), "legacy")},
         {"local", stdio_upstream({"--count-file", count_file}, "legacy", {{"max_restarts", 5}})}}));
    auto client = connect_client(runner.url(), true);
    for (int i = 0; i < 200; ++i) {
        const auto outcome =
            call_tool(*client, "web__annotated", {{"region", "eu-" + std::to_string(i)}});
        ASSERT_FALSE(outcome.threw || outcome.is_error) << outcome.text;
        EXPECT_EQ(outcome.text, "region=eu-" + std::to_string(i));
    }
    EXPECT_EQ(modern.state().annotated.load(), 200U) << "each call ran exactly once";
    EXPECT_EQ(modern.header_mismatch_rejections(), 0U);

    // Calls of the legacy upstream that do not overlap keep to the session it opened at start.
    for (int i = 0; i < 20; ++i) {
        ASSERT_FALSE(call_tool(*client, "old__echo", {{"text", "x"}}).is_error);
    }
    EXPECT_EQ(legacy.session_count(), 1U);
    EXPECT_EQ(legacy.state().echoes.load(), 20U);

    // After the launched server restarts, its calls go on.
    EXPECT_EQ(call_tool(*client, "local__count").text, "1");
    const auto crashed = call_tool(*client, "local__crash");
    EXPECT_TRUE(crashed.is_error) << crashed.text;
    EXPECT_EQ(crashed.text.rfind("upstream unavailable", 0), 0U) << crashed.text;
    std::size_t succeeded = 0;
    for (int i = 0; i < 200; ++i) {
        const auto outcome = call_tool(*client, "local__count");
        succeeded += outcome.is_error || outcome.threw ? 0 : 1;
    }
    EXPECT_EQ(succeeded, 200U);
    EXPECT_EQ(count_lines(count_file), 201U) << "each call ran exactly once";
}

TEST(ErrorMapping, RegisteredHandlerPaths) {
    ScriptedUpstream failing([](const nlohmann::json& message) -> std::optional<ScriptedReply> {
        if (message.value("method", "") == "tools/call") {
            return ScriptedUpstream::error(message, -32000, "the upstream failed: boom");
        }
        return std::nullopt;
    });
    auto stopped = std::make_unique<HttpFixture>();
    HttpFixture slow;
    auto config = test_config({{"fail", http_upstream(failing.url(), "modern")},
                               {"gone", http_upstream(stopped->url(), "modern")},
                               {"slow", http_upstream(slow.url(), "modern")}});
    config["limits"]["call_timeout_ms"] = 500;
    GatewayRunner runner(config);
    auto client = connect_client(runner.url(), true);

    const auto error = call_tool(*client, "fail__echo", {{"text", "x"}});
    EXPECT_TRUE(error.is_error);
    EXPECT_EQ(error.text.rfind("upstream error", 0), 0U) << error.text;
    EXPECT_NE(error.text.find("boom"), std::string::npos);

    stopped.reset();
    const auto unreachable = call_tool(*client, "gone__echo", {{"text", "x"}});
    EXPECT_TRUE(unreachable.is_error);
    EXPECT_EQ(unreachable.text.rfind("upstream unavailable", 0), 0U) << unreachable.text;

    const auto timed_out = call_tool(*client, "slow__slow", {{"ms", 3000}});
    EXPECT_TRUE(timed_out.is_error);
    EXPECT_EQ(timed_out.text.rfind("upstream timed out", 0), 0U) << timed_out.text;

    const auto unknown = call_tool(*client, "fail__missing");
    EXPECT_TRUE(unknown.threw);
    EXPECT_EQ(unknown.code, -32602) << unknown.text;
}

TEST(OutputSchema, ForwardedToolsListNoSchemaAndPassStructuredContent) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"web", http_upstream(upstream.url(), "modern")}}));
    for (const bool modern : {true, false}) {
        auto client = connect_client(runner.url(), modern);
        const auto raw = client->sync().send_request("tools/list", nlohmann::json::object());
        bool listed = false;
        for (const auto& tool : raw.at("tools")) {
            EXPECT_FALSE(tool.contains("outputSchema")) << tool.dump();
            listed = listed || tool.at("name") == "web__structured";
        }
        EXPECT_TRUE(listed);
        const auto result = client->sync().call_tool("web__structured", nlohmann::json::object());
        ASSERT_TRUE(result.structuredContent);
        EXPECT_EQ(*result.structuredContent, (nlohmann::json{{"value", 42}}));
        EXPECT_FALSE(result.isError.value_or(false));
    }
}

TEST(UpstreamRestart, InFlightToolCallBecomesErrorResult) {
    GatewayRunner runner(test_config({{"local", stdio_upstream({}, "legacy", {{"max_restarts", 3}})}}));
    auto slow_client = connect_client(runner.url(), true);
    auto client = connect_client(runner.url(), true);
    auto in_flight = std::async(
        std::launch::async, [&] { return call_tool(*slow_client, "local__slow", {{"ms", 10000}}); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    (void)call_tool(*client, "local__crash");
    const auto ended = in_flight.get();
    EXPECT_TRUE(ended.is_error);
    EXPECT_EQ(ended.text.rfind("upstream unavailable", 0), 0U) << ended.text;

    EXPECT_TRUE(GatewayRunner::wait_for([&] {
        const auto outcome = call_tool(*client, "local__echo", {{"text", "back"}});
        return !outcome.is_error && outcome.text == "back";
    }));
    const auto text = metrics_text(runner);
    EXPECT_EQ(metric_value(text, "junction_catalog_stale{upstream=\"local\"}"), 0.0);
    EXPECT_EQ(metric_value(text, "junction_upstream_restarts_total{upstream=\"local\"}"), 1.0);
}

TEST(Notifications, UnsupportedUpstreamNotificationsAreDroppedAndCounted) {
    GatewayRunner runner(test_config({{"local", stdio_upstream({}, "legacy")}}));
    auto client = connect_client(runner.url(), true);
    EXPECT_FALSE(call_tool(*client, "local__log").is_error);
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] { return runner.gateway().metrics().dropped(DroppedKind::eLog) >= 1; }));
    EXPECT_EQ(metric_value(metrics_text(runner), "junction_catalog_stale{upstream=\"local\"}"), 0.0);
    EXPECT_FALSE(call_tool(*client, "local__notify_changed").is_error);
    EXPECT_TRUE(GatewayRunner::wait_for([&] {
        return metric_value(metrics_text(runner), "junction_catalog_stale{upstream=\"local\"}") == 1.0;
    }));
    EXPECT_TRUE(runner.logged("upstream_catalog_stale"));
}

TEST(EraPairs, ForwardedCallsExecuteExactlyOnce) {
    FixtureOptions modern_only;
    modern_only.legacy = false;
    HttpFixture modern(modern_only);
    FixtureOptions legacy_only;
    legacy_only.modern = false;
    HttpFixture legacy(legacy_only);
    GatewayRunner runner(test_config({{"mod", http_upstream(modern.url(), "modern")},
                                      {"leg", http_upstream(legacy.url(), "legacy")}}));
    std::uint64_t expected = 0;
    for (const bool downstream_modern : {true, false}) {
        auto client = connect_client(runner.url(), downstream_modern);
        const auto names = all_tool_names(*client);
        const std::set<std::string> listed(names.begin(), names.end());
        EXPECT_TRUE(listed.contains("mod__count"));
        EXPECT_TRUE(listed.contains("leg__count"));
        for (int i = 0; i < 50; ++i) {
            ASSERT_FALSE(call_tool(*client, "mod__count").is_error);
            ASSERT_FALSE(call_tool(*client, "leg__count").is_error);
        }
        expected += 50;
        EXPECT_EQ(modern.state().counted.load(), expected) << "downstream modern=" << downstream_modern;
        EXPECT_EQ(legacy.state().counted.load(), expected) << "downstream modern=" << downstream_modern;
    }
}

/// Waits @p delay on the coroutine's executor.
mcp::Task<void> pause(std::chrono::milliseconds delay) {
    if (delay.count() > 0) {
        auto executor = co_await boost::asio::this_coro::executor;
        boost::asio::steady_timer timer(executor, delay);
        co_await timer.async_wait(boost::asio::use_awaitable);
    }
}

/// A connected client that declares elicitation, sampling and roots, answers each question after
/// @p delay and counts the questions in @p asked.
std::unique_ptr<mcp::Client> answering_client(const std::string& url, bool modern,
                                              std::atomic<int>& asked,
                                              std::chrono::milliseconds delay = {}) {
    auto client = std::make_unique<mcp::Client>(mcp::Endpoint::http(url), client_options(modern));
    client->on_elicitation(
        [&asked, delay](const mcp::ElicitRequestParams&) -> mcp::Task<mcp::ElicitResult> {
            asked.fetch_add(1);
            co_await pause(delay);
            co_return nlohmann::json{{"action", "accept"}, {"content", {{"name", "Ada"}}}}
                .get<mcp::ElicitResult>();
        });
    client->on_sampling(
        [&asked, delay](const mcp::CreateMessageRequestParams&) -> mcp::Task<mcp::CreateMessageResult> {
            asked.fetch_add(1);
            co_await pause(delay);
            co_return nlohmann::json{{"role", "assistant"},
                                     {"content", {{"type", "text"}, {"text", "sampled"}}},
                                     {"model", "test-model"}}
                .get<mcp::CreateMessageResult>();
        });
    client->on_roots_list([&asked, delay](const nlohmann::json&) -> mcp::Task<mcp::ListRootsResult> {
        asked.fetch_add(1);
        co_await pause(delay);
        co_return nlohmann::json{{"roots", {{{"uri", "file:///work"}, {"name", "work"}}}}}
            .get<mcp::ListRootsResult>();
    });
    client->sync().connect("junction-test", "1.0");
    return client;
}

TEST(InputRequired, QuestionsReachAClientThatDeclaresThem) {
    FixtureOptions modern_only;
    modern_only.legacy = false;
    HttpFixture modern(modern_only);
    FixtureOptions legacy_only;
    legacy_only.modern = false;
    HttpFixture legacy(legacy_only);
    GatewayRunner runner(test_config({{"mod", http_upstream(modern.url(), "modern")},
                                      {"leg", http_upstream(legacy.url(), "legacy")}}));
    for (const bool downstream_modern : {true, false}) {
        SCOPED_TRACE(downstream_modern ? "a 2026-07-28 client" : "a legacy client");
        std::atomic<int> asked{0};
        auto client = answering_client(runner.url(), downstream_modern, asked);
        // A server of revision 2026-07-28 asks in the answer to the call, and the gateway asks the
        // client in turn.
        for (const auto& [kind, answer] : std::vector<std::pair<std::string, std::string>>{
                 {"elicit", "\"Ada\""}, {"sample", "\"sampled\""}, {"roots", "file:///work"}}) {
            const auto outcome = call_tool(*client, "mod__ask", {{"kind", kind}});
            EXPECT_FALSE(outcome.is_error || outcome.threw) << kind << ": " << outcome.text;
            EXPECT_EQ(outcome.text.rfind("answered: ", 0), 0U) << kind << ": " << outcome.text;
            EXPECT_NE(outcome.text.find(answer), std::string::npos) << kind << ": " << outcome.text;
        }
        EXPECT_EQ(asked.load(), 3);
        // A server of an earlier revision asks with requests of its own, which the gateway does
        // not pass on.
        for (const char* kind : {"elicit", "sample", "roots"}) {
            const auto outcome = call_tool(*client, "leg__ask", {{"kind", kind}});
            EXPECT_TRUE(outcome.is_error || outcome.threw) << kind << ": " << outcome.text;
        }
        EXPECT_EQ(asked.load(), 3) << "a legacy server's question reached the client";
    }
}

TEST(InputRequired, AClientThatDeclaresNoAnswersIsNotAsked) {
    FixtureOptions modern_only;
    modern_only.legacy = false;
    HttpFixture modern(modern_only);
    GatewayRunner runner(test_config({{"mod", http_upstream(modern.url(), "modern")}}));
    for (const bool downstream_modern : {true, false}) {
        auto client = connect_client(runner.url(), downstream_modern);
        for (const char* kind : {"elicit", "sample", "roots"}) {
            const auto outcome = call_tool(*client, "mod__ask", {{"kind", kind}});
            EXPECT_TRUE(outcome.is_error || outcome.threw)
                << kind << " downstream modern=" << downstream_modern << ": " << outcome.text;
        }
        if (downstream_modern) {
            nlohmann::json params = {{"name", "mod__echo"},
                                     {"arguments", {{"text", "x"}}},
                                     {"requestState", "not-parked"},
                                     {"inputResponses", nlohmann::json::object()}};
            try {
                (void)client->sync().send_request("tools/call", params);
                ADD_FAILURE() << "a retry naming an unparked request state was accepted";
            } catch (const mcp::McpError& error) {
                EXPECT_EQ(error.code(), -32602) << error.message();
            }
        }
    }
}

TEST(InputRequired, TimeWaitingForTheClientIsNotCountedAgainstTheCallTimeout) {
    FixtureOptions modern_only;
    modern_only.legacy = false;
    HttpFixture modern(modern_only);
    auto config = test_config({{"mod", http_upstream(modern.url(), "modern")}});
    config["limits"]["call_timeout_ms"] = 500;
    GatewayRunner runner(config);
    for (const bool downstream_modern : {true, false}) {
        SCOPED_TRACE(downstream_modern ? "a 2026-07-28 client" : "a legacy client");
        std::atomic<int> asked{0};
        auto client =
            answering_client(runner.url(), downstream_modern, asked, std::chrono::milliseconds(1200));
        const auto outcome = call_tool(*client, "mod__ask", {{"kind", "elicit"}});
        EXPECT_EQ(outcome.text.rfind("answered: ", 0), 0U) << outcome.text;
        EXPECT_EQ(asked.load(), 1);
        // A server that does not answer still runs into the call timeout.
        EXPECT_EQ(call_tool(*client, "mod__slow", {{"ms", 3000}}).text,
                  "upstream timed out: no answer within 500 ms");
    }
}

TEST(PromptsAndResources, ForwardedAndMapped) {
    HttpFixture upstream;
    const std::string readme = "mcpj:web:fixture://doc/readme";
    for (const char* era : {"modern", "legacy"}) {
        SCOPED_TRACE(era);
        GatewayRunner runner(test_config({{"web", http_upstream(upstream.url(), era)}}));
        for (const bool modern : {true, false}) {
            auto client = connect_client(runner.url(), modern);
            const auto prompts = client->sync().list_prompts();
            std::set<std::string> prompt_names;
            for (const auto& prompt : prompts.prompts) {
                prompt_names.insert(prompt.name);
            }
            EXPECT_EQ(prompt_names, (std::set<std::string>{"web__greet", "web__broken"}));
            const auto greeting = client->sync().get_prompt("web__greet", {{"name", "Ada"}});
            ASSERT_EQ(greeting.messages.size(), 1U);
            EXPECT_EQ(nlohmann::json(greeting.messages[0].content).value("text", ""), "Hello, Ada");
            try {
                (void)client->sync().get_prompt("web__broken");
                ADD_FAILURE() << "the broken prompt succeeded";
            } catch (const mcp::McpError& error) {
                EXPECT_EQ(error.code(), -32603);
            }

            const auto resources = client->sync().list_resources();
            std::set<std::string> uris;
            for (const auto& resource : resources.resources) {
                uris.insert(resource.uri);
            }
            EXPECT_TRUE(uris.contains(readme));
            EXPECT_TRUE(uris.contains("mcpj:web:fixture://doc/parts"));
            const auto read = client->sync().read_resource(readme);
            ASSERT_EQ(read.contents.size(), 1U);
            const nlohmann::json first = read.contents[0];
            EXPECT_EQ(first.value("uri", ""), readme);
            EXPECT_EQ(first.value("text", ""), "readme text");
            const auto parts = client->sync().read_resource("mcpj:web:fixture://doc/parts");
            ASSERT_EQ(parts.contents.size(), 2U);
            EXPECT_EQ(nlohmann::json(parts.contents[0]).value("uri", ""),
                      "mcpj:web:fixture://doc/parts#1");
            EXPECT_EQ(nlohmann::json(parts.contents[1]).value("uri", ""),
                      "mcpj:web:fixture://doc/parts#2");
            try {
                (void)client->sync().read_resource("mcpj:web:fixture://doc/broken");
                ADD_FAILURE() << "the broken resource succeeded";
            } catch (const mcp::McpError& error) {
                EXPECT_EQ(error.code(), -32603);
            }
            try {
                (void)client->sync().read_resource("mcpj:web:missing");
                ADD_FAILURE() << "an unknown resource was read";
            } catch (const mcp::McpError& error) {
                EXPECT_EQ(error.code(), modern ? -32602 : -32002);
                ASSERT_TRUE(error.data());
                EXPECT_EQ(error.data()->value("uri", ""), "mcpj:web:missing");
            }
            // An upstream's refusal of the request's params, and its answer that a resource is
            // missing, reach the client as the gateway's own refusals do.
            try {
                (void)client->sync().get_prompt("web__greet", {{"name", ""}});
                ADD_FAILURE() << "an empty name was accepted";
            } catch (const mcp::McpError& error) {
                EXPECT_EQ(error.code(), -32602);
                EXPECT_NE(error.message().find("must not be empty"), std::string::npos)
                    << error.message();
            }
            try {
                (void)client->sync().read_resource("mcpj:web:fixture://doc/gone");
                ADD_FAILURE() << "a missing resource was read";
            } catch (const mcp::McpError& error) {
                EXPECT_EQ(error.code(), modern ? -32602 : -32002);
                ASSERT_TRUE(error.data());
                EXPECT_EQ(error.data()->value("uri", ""), "mcpj:web:fixture://doc/gone");
            }
        }
    }
}

TEST(ResourceTemplates, ListedReadAndCompletedInEveryEraPair) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"mod", http_upstream(upstream.url(), "modern")},
                                      {"leg", http_upstream(upstream.url(), "legacy")}}));
    for (const bool modern : {true, false}) {
        SCOPED_TRACE(modern ? "modern client" : "legacy client");
        auto client = connect_client(runner.url(), modern);
        std::set<std::string> listed;
        for (const auto& item : client->sync().list_resource_templates().resourceTemplates) {
            listed.insert(item.uriTemplate);
        }
        EXPECT_EQ(listed, (std::set<std::string>{"mcpj:leg:fixture://item/{id}",
                                                 "mcpj:mod:fixture://item/{id}"}));
        for (const std::string id : {"mod", "leg"}) {
            SCOPED_TRACE(id);
            const std::string uri = "mcpj:" + id + ":fixture://item/42";
            const auto read = client->sync().read_resource(uri);
            ASSERT_EQ(read.contents.size(), 1U);
            const nlohmann::json content = read.contents[0];
            EXPECT_EQ(content.value("uri", ""), uri);
            EXPECT_EQ(content.value("text", ""), "item 42");

            mcp::CompleteParams params;
            params.ref =
                mcp::ResourceTemplateReference{"ref/resource", "mcpj:" + id + ":fixture://item/{id}"};
            params.argument = {"id", "t"};
            const auto result = client->sync().complete(params);
            EXPECT_EQ(result.completion.values, (std::vector<std::string>{"two", "three"}));
        }
    }
    EXPECT_EQ(upstream.state().reads.load(), 4U);
}

TEST(ResourceTemplates, BadEntriesAreSkippedAndAServerWithoutTemplatesKeepsItsResources) {
    const auto serve = [](nlohmann::json templates) {
        return [templates = std::move(templates)](
                   const nlohmann::json& message) -> std::optional<ScriptedReply> {
            const std::string method = message.value("method", std::string());
            if (method == "server/discover") {
                return ScriptedUpstream::result(
                    message, {{"resultType", "complete"},
                              {"supportedVersions", {"2026-07-28"}},
                              {"capabilities", {{"resources", nlohmann::json::object()}}},
                              {"_meta",
                               {{"io.modelcontextprotocol/serverInfo",
                                 {{"name", "scripted"}, {"version", "1"}}}}}});
            }
            if (method == "resources/list") {
                return ScriptedUpstream::result(message,
                                                {{"resources", {{{"uri", "s://a"}, {"name", "a"}}}}});
            }
            if (method == "resources/templates/list" && !templates.is_null()) {
                return ScriptedUpstream::result(message, {{"resourceTemplates", templates}});
            }
            return std::nullopt;
        };
    };
    ScriptedUpstream plain(serve(nullptr));
    ScriptedUpstream mixed(serve({{{"uriTemplate", "s://t/{x}"}, {"name", "t"}},
                                  {{"name", "no template"}},
                                  {{"uriTemplate", ""}, {"name", "empty"}},
                                  {{"uriTemplate", "s://t/{x}"}, {"name", "again"}}}));
    GatewayRunner runner(
        test_config({{"plain", http_upstream(plain.url(), "modern", {{"clients", 1}})},
                     {"mixed", http_upstream(mixed.url(), "modern", {{"clients", 1}})}}));
    EXPECT_EQ(plain.requests("resources/templates/list"), 1U);
    auto client = connect_client(runner.url(), true);
    std::set<std::string> uris;
    for (const auto& resource : client->sync().list_resources().resources) {
        uris.insert(resource.uri);
    }
    EXPECT_EQ(uris, (std::set<std::string>{"mcpj:mixed:s://a", "mcpj:plain:s://a"}));
    std::set<std::string> templates;
    for (const auto& item : client->sync().list_resource_templates().resourceTemplates) {
        templates.insert(item.uriTemplate);
    }
    EXPECT_EQ(templates, std::set<std::string>{"mcpj:mixed:s://t/{x}"});
    const auto text = metrics_text(runner);
    EXPECT_EQ(metric_value(text, "junction_catalog_excluded_total{upstream=\"mixed\"}"), 3.0) << text;
    EXPECT_EQ(metric_value(text, "junction_catalog_excluded_total{upstream=\"plain\"}"), 0.0) << text;
    for (const char* reason : {"malformed entry", "empty URI template", "listed twice"}) {
        EXPECT_TRUE(runner.logged(reason)) << reason;
    }
}

TEST(Cancellation, ClientCancelReachesTheUpstreamInEveryEraPair) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"mod", http_upstream(upstream.url(), "modern")},
                                      {"leg", http_upstream(upstream.url(), "legacy")}}));
    std::uint64_t cancelled = 0;
    for (const bool downstream_modern : {true, false}) {
        auto client = connect_client(runner.url(), downstream_modern);
        for (const std::string id : {"mod", "leg"}) {
            SCOPED_TRACE(id +
                         (downstream_modern ? " from a 2026-07-28 client" : " from a legacy client"));
            const auto started = upstream.state().slow_started.load();
            mcp::CancellationToken token;
            mcp::RequestOptions options;
            options.cancellation = token;
            auto call = std::async(std::launch::async, [&client, &id, &options] {
                try {
                    client->sync().call_tool(id + "__slow", {{"ms", 30000}}, options);
                    return 0;
                } catch (const mcp::McpError& error) {
                    return error.code();
                }
            });
            ASSERT_TRUE(GatewayRunner::wait_for(
                [&] { return upstream.state().slow_started.load() > started; }));
            const auto cancelled_at = std::chrono::steady_clock::now();
            token.cancel();
            EXPECT_EQ(call.get(), mcp::constants::jsonrpc::g_REQUEST_CANCELLED);
            ++cancelled;
            // The upstream sees the cancellation long before the call would end. A server notices a
            // 2026-07-28 client that closed its connection at a disconnect probe, once a second, so
            // each 2026-07-28 hop adds about a second.
            EXPECT_TRUE(GatewayRunner::wait_for(
                [&] { return upstream.state().slow_cancelled.load() == cancelled; },
                std::chrono::seconds(8)));
            EXPECT_LT(std::chrono::steady_clock::now() - cancelled_at, std::chrono::seconds(8));
        }
    }
    EXPECT_TRUE(GatewayRunner::wait_for([&] {
        auto& metrics = runner.gateway().metrics();
        return metrics.upstream("mod").calls_of(Method::eToolsCall, Outcome::eCancelled) == 2 &&
               metrics.upstream("leg").calls_of(Method::eToolsCall, Outcome::eCancelled) == 2;
    }));
    // A call that is not cancelled still completes.
    auto client = connect_client(runner.url(), true);
    EXPECT_EQ(call_tool(*client, "mod__slow", {{"ms", 50}}).text, "done");
}

TEST(Progress, ReachesTheClientThatAskedInEveryEraPair) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"mod", http_upstream(upstream.url(), "modern")},
                                      {"leg", http_upstream(upstream.url(), "legacy")}}));
    for (const bool downstream_modern : {true, false}) {
        auto client = connect_client(runner.url(), downstream_modern);
        for (const std::string id : {"mod", "leg"}) {
            SCOPED_TRACE(id +
                         (downstream_modern ? " from a 2026-07-28 client" : " from a legacy client"));
            std::mutex mutex;
            std::vector<mcp::ProgressNotificationParams> reports;
            mcp::RequestOptions options;
            options.on_progress = [&mutex, &reports](const mcp::ProgressNotificationParams& progress) {
                std::scoped_lock lock(mutex);
                reports.push_back(progress);
            };
            const auto tokens = upstream.state().progress_tokens.load();
            const auto result = client->sync().call_tool(id + "__progress", {{"steps", 3}}, options);
            EXPECT_FALSE(result.isError.value_or(false));
            EXPECT_EQ(upstream.state().progress_tokens.load(), tokens + 1);
            {
                std::scoped_lock lock(mutex);
                ASSERT_FALSE(reports.empty());
                for (std::size_t i = 1; i < reports.size(); ++i) {
                    EXPECT_LT(reports[i - 1].progress, reports[i].progress);
                }
                // The last report reaches the client before the answer.
                EXPECT_EQ(reports.back().progress, 3.0);
                EXPECT_EQ(reports.back().total, 3.0);
                EXPECT_EQ(reports.back().message, "step 3");
            }

            // For a client that asks for no progress, the gateway asks the upstream for none.
            EXPECT_EQ(call_tool(*client, id + "__progress", {{"steps", 2}}).text, "done");
            EXPECT_EQ(upstream.state().progress_tokens.load(), tokens + 1);
        }
    }
}

/// The URIs of the notifications/resources/updated a client received.
struct UpdateLog {
    std::mutex mutex;
    std::vector<std::string> uris;

    std::size_t count(const std::string& uri) {
        std::scoped_lock lock(mutex);
        return static_cast<std::size_t>(std::count(uris.begin(), uris.end(), uri));
    }
};

std::shared_ptr<UpdateLog> record_updates(mcp::Client& client) {
    auto log = std::make_shared<UpdateLog>();
    client.on_notification("notifications/resources/updated", [log](const nlohmann::json& params) {
        std::scoped_lock lock(log->mutex);
        log->uris.push_back(params.value("uri", std::string()));
    });
    return log;
}

/// Has upstream @p id report its resource @p original as updated until @p log holds one more
/// update of @p listed: the gateway subscribes at the upstream after it answers the client.
bool touch_until_updated(mcp::Client& toucher, const std::string& id, const std::string& original,
                         UpdateLog& log, const std::string& listed) {
    const std::size_t before = log.count(listed);
    return GatewayRunner::wait_for([&] {
        (void)call_tool(toucher, id + "__touch", {{"uri", original}});
        return log.count(listed) > before;
    });
}

TEST(Subscriptions, UpdatesReachTheSubscribedClientsInEveryEraPair) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"mod", http_upstream(upstream.url(), "modern")},
                                      {"leg", http_upstream(upstream.url(), "legacy")}}));
    auto toucher = connect_client(runner.url(), true);
    for (const std::string id : {"mod", "leg"}) {
        SCOPED_TRACE(id);
        auto legacy = connect_client(runner.url(), false);
        auto legacy_updates = record_updates(*legacy);
        const std::string readme = "mcpj:" + id + ":fixture://doc/readme";
        legacy->sync().subscribe_resource(readme);
        EXPECT_TRUE(touch_until_updated(*toucher, id, "fixture://doc/readme", *legacy_updates, readme));

        auto modern = connect_client(runner.url(), true);
        auto modern_updates = record_updates(*modern);
        const std::string parts = "mcpj:" + id + ":fixture://doc/parts";
        mcp::SubscriptionFilter filter;
        filter.resourceSubscriptions = {parts};
        auto stream = modern->sync().listen(filter);
        EXPECT_EQ(stream.acknowledged().resourceSubscriptions, filter.resourceSubscriptions);
        EXPECT_TRUE(touch_until_updated(*toucher, id, "fixture://doc/parts", *modern_updates, parts));
        auto event = stream.sync().next();
        ASSERT_TRUE(event.has_value());
        EXPECT_EQ(event->method, "notifications/resources/updated");
        EXPECT_EQ(event->params.value("uri", std::string()), parts);

        // Each client gets the updates of the resources it subscribed to, and no others.
        EXPECT_TRUE(touch_until_updated(*toucher, id, "fixture://doc/readme", *legacy_updates, readme));
        EXPECT_EQ(modern_updates->count(readme), 0U);
        EXPECT_EQ(legacy_updates->count(parts), 0U);
        stream.sync().close();
    }
}

TEST(Subscriptions, TheUpstreamIsSubscribedWhileAStreamWantsTheResource) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"mod", http_upstream(upstream.url(), "modern")},
                                      {"leg", http_upstream(upstream.url(), "legacy")}}));
    auto client = connect_client(runner.url(), true);
    mcp::SubscriptionFilter filter;
    filter.resourceSubscriptions = {"mcpj:mod:fixture://doc/readme", "mcpj:leg:fixture://doc/readme"};
    auto first = client->sync().listen(filter);
    auto second = client->sync().listen(filter);
    auto& state = upstream.state();
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] { return state.streams_opened.load() == 1 && state.subscribed.load() == 1; }));

    first.sync().close();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(state.streams_closed.load(), 0U);
    EXPECT_EQ(state.unsubscribed.load(), 0U);

    second.sync().close();
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] { return state.streams_closed.load() == 1 && state.unsubscribed.load() == 1; }));
    EXPECT_EQ(state.streams_opened.load(), 1U);
    EXPECT_EQ(state.subscribed.load(), 1U);
}

TEST(Subscriptions, AClientCannotEndTheUpdatesOfAnother) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"leg", http_upstream(upstream.url(), "legacy")}}));
    auto toucher = connect_client(runner.url(), true);
    auto subscriber = connect_client(runner.url(), false);
    auto updates = record_updates(*subscriber);
    const std::string readme = "mcpj:leg:fixture://doc/readme";
    subscriber->sync().subscribe_resource(readme);
    EXPECT_TRUE(touch_until_updated(*toucher, "leg", "fixture://doc/readme", *updates, readme));

    auto other = connect_client(runner.url(), false);
    other->sync().subscribe_resource(readme);
    other->sync().unsubscribe_resource(readme);
    other->close();
    EXPECT_TRUE(touch_until_updated(*toucher, "leg", "fixture://doc/readme", *updates, readme));
    EXPECT_EQ(upstream.state().subscribed.load(), 1U);
    EXPECT_EQ(upstream.state().unsubscribed.load(), 0U);
}

TEST(Subscriptions, ASessionsSubscriptionEndsWithItsUnsubscribeOrItsEnd) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"mod", http_upstream(upstream.url(), "modern")},
                                      {"leg", http_upstream(upstream.url(), "legacy")}}));
    const std::vector<std::string> uris = {"mcpj:mod:fixture://doc/readme",
                                           "mcpj:leg:fixture://doc/readme"};
    auto& state = upstream.state();

    auto first = connect_client(runner.url(), false);
    for (const auto& uri : uris) {
        first->sync().subscribe_resource(uri);
    }
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] { return state.streams_opened.load() == 1 && state.subscribed.load() == 1; }));
    for (const auto& uri : uris) {
        first->sync().unsubscribe_resource(uri);
    }
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] { return state.streams_closed.load() == 1 && state.unsubscribed.load() == 1; }));

    auto second = connect_client(runner.url(), false);
    for (const auto& uri : uris) {
        second->sync().subscribe_resource(uri);
    }
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] { return state.streams_opened.load() == 2 && state.subscribed.load() == 2; }));
    second->close();
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] { return state.streams_closed.load() == 2 && state.unsubscribed.load() == 2; }));
}

TEST(Subscriptions, RefusedForResourcesWhoseServerSendsNoUpdates) {
    FixtureOptions options;
    options.subscriptions = false;
    HttpFixture plain(options);
    GatewayRunner runner(test_config({{"plain", http_upstream(plain.url())}}));
    const auto refusal = [](const std::function<void()>& request) {
        try {
            request();
        } catch (const mcp::McpError& error) {
            return error.code();
        }
        return 0;
    };
    auto legacy = connect_client(runner.url(), false);
    EXPECT_EQ(refusal([&] { legacy->sync().subscribe_resource("mcpj:plain:fixture://doc/readme"); }),
              mcp::constants::jsonrpc::g_INVALID_PARAMS);
    EXPECT_EQ(refusal([&] { legacy->sync().subscribe_resource("mcpj:other:fixture://doc/readme"); }),
              mcp::constants::jsonrpc::g_RESOURCE_NOT_FOUND);
    EXPECT_EQ(refusal([&] { legacy->sync().subscribe_resource("fixture://doc/readme"); }),
              mcp::constants::jsonrpc::g_RESOURCE_NOT_FOUND);

    auto modern = connect_client(runner.url(), true);
    for (const std::string uri :
         {"mcpj:plain:fixture://doc/readme", "mcpj:other:fixture://doc/readme"}) {
        SCOPED_TRACE(uri);
        mcp::SubscriptionFilter filter;
        filter.resourceSubscriptions = {uri};
        EXPECT_EQ(refusal([&] { (void)modern->sync().listen(filter); }),
                  mcp::constants::jsonrpc::g_INVALID_PARAMS);
    }
}

TEST(Subscriptions, RenewedWhenTheServerRestarts) {
    GatewayRunner runner(test_config({{"leg", stdio_upstream({}, "legacy", {{"max_restarts", 3}})},
                                      {"mod", stdio_upstream({}, "modern", {{"max_restarts", 3}})}}));
    auto toucher = connect_client(runner.url(), true);
    auto client = connect_client(runner.url(), false);
    auto updates = record_updates(*client);
    for (const std::string id : {"leg", "mod"}) {
        SCOPED_TRACE(id);
        const std::string readme = "mcpj:" + id + ":fixture://doc/readme";
        client->sync().subscribe_resource(readme);
        EXPECT_TRUE(touch_until_updated(*toucher, id, "fixture://doc/readme", *updates, readme));

        const std::size_t before = updates->count(readme);
        (void)call_tool(*toucher, id + "__crash");
        // The new process may have changed the resource while no update could come: the gateway
        // reports it as updated.
        EXPECT_TRUE(GatewayRunner::wait_for([&] { return updates->count(readme) > before; }));
        EXPECT_TRUE(touch_until_updated(*toucher, id, "fixture://doc/readme", *updates, readme));
    }
}

TEST(Completion, ForwardsPromptCompletionsWithTheUpstreamName) {
    HttpFixture upstream;
    FixtureOptions silent;
    silent.completions = false;
    HttpFixture without(silent);
    GatewayRunner runner(test_config({{"mod", http_upstream(upstream.url(), "modern")},
                                      {"leg", http_upstream(upstream.url(), "legacy")},
                                      {"quiet", http_upstream(without.url(), "modern")}}));
    for (const bool downstream_modern : {true, false}) {
        auto client = connect_client(runner.url(), downstream_modern);
        for (const std::string id : {"mod", "leg"}) {
            SCOPED_TRACE(id);
            mcp::CompleteParams params;
            params.ref = mcp::PromptReference{"ref/prompt", id + "__greet"};
            params.argument = {"name", "al"};
            const auto result = client->sync().complete(params);
            EXPECT_EQ(result.completion.values, (std::vector<std::string>{"albert", "alice"}));
            EXPECT_EQ(result.completion.total, 2);
            // The upstream's refusal of an argument it does not know is passed on.
            auto wrong = params;
            wrong.argument = {"mood", "a"};
            try {
                (void)client->sync().complete(wrong);
                ADD_FAILURE() << "an unknown argument completed";
            } catch (const mcp::McpError& error) {
                EXPECT_EQ(error.code(), mcp::constants::jsonrpc::g_INVALID_PARAMS);
                EXPECT_NE(error.message().find("no argument mood"), std::string::npos)
                    << error.message();
            }
        }
        // An upstream that does not complete gets no request and gives no values.
        mcp::CompleteParams quiet;
        quiet.ref = mcp::PromptReference{"ref/prompt", "quiet__greet"};
        quiet.argument = {"name", "al"};
        EXPECT_TRUE(client->sync().complete(quiet).completion.values.empty());
        // A resource template the gateway does not list fails as an unknown prompt does.
        mcp::CompleteParams resource;
        resource.ref = mcp::ResourceTemplateReference{"ref/resource", "mcpj:mod:fixture://doc/{x}"};
        resource.argument = {"x", "a"};
        try {
            (void)client->sync().complete(resource);
            ADD_FAILURE() << "an unknown resource template completed";
        } catch (const mcp::McpError& error) {
            EXPECT_EQ(error.code(), mcp::constants::jsonrpc::g_INVALID_PARAMS);
            EXPECT_NE(error.message().find("Unknown resource template"), std::string::npos)
                << error.message();
        }
        // A prompt the gateway does not list is refused as invalid params.
        mcp::CompleteParams unknown;
        unknown.ref = mcp::PromptReference{"ref/prompt", "mod__nothing"};
        unknown.argument = {"name", "al"};
        try {
            (void)client->sync().complete(unknown);
            ADD_FAILURE() << "an unknown prompt completed";
        } catch (const mcp::McpError& error) {
            EXPECT_EQ(error.code(), mcp::constants::jsonrpc::g_INVALID_PARAMS);
            EXPECT_NE(error.message().find("Unknown prompt"), std::string::npos) << error.message();
        }
    }
    EXPECT_EQ(upstream.state().completions.load(), 8U);
    EXPECT_EQ(without.state().completions.load(), 0U);
    EXPECT_EQ(runner.gateway().metrics().upstream("mod").calls_of(Method::eCompletion, Outcome::eOk),
              2U);
}

}  // namespace
}  // namespace junction::test
