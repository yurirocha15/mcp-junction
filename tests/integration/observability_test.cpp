#include "test_helpers.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace junction::test {
namespace {

TEST(Metrics, CountsMatchKnownCalls) {
    HttpFixture upstream;
    GatewayRunner runner(
        test_config({{"web", http_upstream(upstream.url(), "modern")}}, {{"log_level", "warn"}}));
    auto client = connect_client(runner.url(), true);
    for (int i = 0; i < 1000; ++i) {
        ASSERT_FALSE(call_tool(*client, "web__echo", {{"text", "x"}}).is_error);
    }
    ASSERT_TRUE(call_tool(*client, "web__missing").threw);
    const auto text = metrics_text(runner);
    EXPECT_EQ(metric_value(
                  text, "junction_calls_total{upstream=\"web\",method=\"tools/call\",outcome=\"ok\"}"),
              1000.0)
        << text;
    EXPECT_EQ(metric_value(text, "junction_call_seconds_count{upstream=\"web\",part=\"total\"}"),
              1000.0);
    EXPECT_EQ(metric_value(text, "junction_call_seconds_count{upstream=\"web\",part=\"upstream\"}"),
              1000.0);
    EXPECT_EQ(metric_value(text, "junction_upstream_up{upstream=\"web\"}"), 1.0);
    const std::set<std::string> methods = {"tools/call", "prompts/get", "resources/read"};
    const std::set<std::string> outcomes = {"ok",   "upstream_error", "unavailable",  "timeout",
                                            "busy", "too_large",      "shutting_down"};
    const std::regex sample(
        R"re(^junction_calls_total\{upstream="([^"]*)",method="([^"]*)",outcome="([^"]*)"\} )re");
    std::istringstream lines(text);
    std::string line;
    std::size_t samples = 0;
    while (std::getline(lines, line)) {
        std::smatch match;
        if (std::regex_search(line, match, sample)) {
            ++samples;
            EXPECT_EQ(match[1], "web");
            EXPECT_TRUE(methods.contains(match[2])) << line;
            EXPECT_TRUE(outcomes.contains(match[3])) << line;
        }
    }
    EXPECT_EQ(samples, 1U) << "the unknown tool never reached a handler";
}

TEST(Logs, AreJsonWithRequestIdAndNoSecrets) {
    HttpFixture upstream;
    const EnvLookup env = [](const std::string& name) -> std::optional<std::string> {
        if (name == "LOG_TEST_TOKEN") {
            return std::string("log-planted-secret-42");
        }
        return process_env(name);
    };
    GatewayRunner runner(
        test_config({{"web", http_upstream(upstream.url(), "modern")},
                     {"local", stdio_upstream({}, "legacy", {{"env", {{"T", "${LOG_TEST_TOKEN}"}}}})}},
                    {{"log_level", "info"}}),
        true, env);
    auto client = connect_client(runner.url(), true);
    for (int i = 0; i < 10; ++i) {
        ASSERT_FALSE(call_tool(*client, "web__echo", {{"text", "argument-marker-xyz"}}).is_error);
    }
    (void)call_tool(*client, "local__echo", {{"text", "log-planted-secret-42"}});
    std::set<std::int64_t> ids;
    std::size_t calls = 0;
    for (const auto& line : runner.logs()) {
        nlohmann::json parsed;
        ASSERT_NO_THROW(parsed = nlohmann::json::parse(line)) << line;
        EXPECT_TRUE(parsed.contains("ts") && parsed.contains("level") && parsed.contains("event"))
            << line;
        EXPECT_EQ(line.find("argument-marker-xyz"), std::string::npos) << line;
        EXPECT_EQ(line.find("log-planted-secret-42"), std::string::npos) << line;
        if (parsed["event"] == "call") {
            ++calls;
            ids.insert(parsed.at("request_id").get<std::int64_t>());
            for (const char* key : {"upstream", "method", "name", "outcome", "duration_ms"}) {
                EXPECT_TRUE(parsed.contains(key)) << key << " in " << line;
            }
        }
    }
    EXPECT_EQ(calls, 11U);
    EXPECT_EQ(ids.size(), calls) << "request ids are unique";
}

TEST(Readiness, FollowsUpstreamLossRecoveryAndStartup) {
    const auto port = free_port();
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/mcp";
    auto config =
        test_config({{"web", http_upstream(url, "modern")},
                     {"extra", http_upstream("http://127.0.0.1:" + std::to_string(free_port()) + "/mcp",
                                             "modern", {{"required", false}})}});
    config["limits"]["circuit_failure_threshold"] = 1;
    GatewayRunner runner(config, false);
    // A required upstream down at start: not ready, and the start is tried again.
    EXPECT_TRUE(GatewayRunner::wait_for([&] {
        const auto logs = runner.logs();
        return std::count_if(logs.begin(), logs.end(), [](const std::string& line) {
                   return line.find("upstream_start_failed") != std::string::npos &&
                          line.find("\"web\"") != std::string::npos;
               }) >= 2;
    }));
    EXPECT_EQ(http_request(runner.admin_port(), "GET", "/readyz").status, 503U);

    FixtureOptions options;
    options.port = port;
    auto upstream = std::make_unique<HttpFixture>(options);
    ASSERT_TRUE(
        GatewayRunner::wait_for([&] { return runner.gateway().ready(); }, std::chrono::seconds(30)));
    const auto ready = http_request(runner.admin_port(), "GET", "/readyz");
    EXPECT_EQ(ready.status, 200U);
    const auto state = nlohmann::json::parse(ready.body);
    EXPECT_TRUE(state["upstreams"]["web"]["available"].get<bool>());
    EXPECT_FALSE(state["upstreams"]["extra"]["listed"].get<bool>())
        << "an optional upstream down at start";

    // Loss: the upstream stops answering, the circuit opens.
    upstream.reset();
    auto client = connect_client(runner.url(), true);
    EXPECT_TRUE(call_tool(*client, "web__echo", {{"text", "x"}}).is_error);
    EXPECT_TRUE(GatewayRunner::wait_for([&] { return !runner.gateway().ready(); }));
    EXPECT_EQ(http_request(runner.admin_port(), "GET", "/readyz").status, 503U);
    const auto refused = call_tool(*client, "web__echo", {{"text", "x"}});
    EXPECT_EQ(refused.text.rfind("upstream unavailable", 0), 0U) << refused.text;

    // Recovery: the probe finds it back.
    upstream = std::make_unique<HttpFixture>(options);
    EXPECT_TRUE(GatewayRunner::wait_for([&] { return runner.gateway().ready(); }));
    EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "again"}}).text, "again");
}

TEST(AdminListener, BindsLoopbackAndIsAbsentFromPublicPort) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"web", http_upstream(upstream.url(), "modern")}}));
    EXPECT_EQ(runner.gateway().config().admin_host, "127.0.0.1");
    for (const char* path : {"/metrics", "/healthz", "/readyz"}) {
        const auto admin = http_request(runner.admin_port(), "GET", path);
        EXPECT_EQ(admin.status, 200U) << path;
        const auto public_port =
            http_request(runner.port(), "GET", path, {{"Accept", "text/event-stream"}});
        EXPECT_NE(public_port.status, 200U) << path << " answered on the MCP port";
        EXPECT_EQ(public_port.body.find("junction_"), std::string::npos) << path;
    }
    EXPECT_EQ(http_request(runner.admin_port(), "GET", "/other").status, 404U);
    EXPECT_EQ(http_request(runner.admin_port(), "POST", "/metrics").status, 405U);
    nlohmann::json wildcard = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    wildcard["admin"]["host"] = "0.0.0.0";
    EXPECT_THROW((void)parse_config(wildcard, "a.json"), ConfigError);
}

TEST(AdminMetrics, AbsentFromPublicListener) {
    HttpFixture upstream;
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["admin"]["enabled"] = false;
    GatewayRunner runner(config);
    EXPECT_EQ(runner.admin_port(), 0);
    const auto body =
        modern_request(1, "tools/call", {{"name", "web__echo"}, {"arguments", {{"text", "hi"}}}});
    EXPECT_EQ(http_request(runner.port(), "POST", "/mcp", modern_headers(body), body.dump()).status,
              200U);
    for (const char* path : {"/metrics", "/mcp/metrics"}) {
        const auto answer = http_request(runner.port(), "GET", path, {{"Accept", "text/event-stream"}});
        EXPECT_EQ(answer.body.find("junction_calls_total"), std::string::npos) << path;
    }
}

TEST(Supervisor, BacksOffFlappingUpstream) {
    const auto starts = test_dir() + "/starts";
    std::filesystem::remove(starts);
    GatewayRunner runner(
        test_config({{"flap", stdio_upstream({"--starts-file", starts, "--serve-first-only"}, "legacy",
                                             {{"max_restarts", 3}})}},
                    {{"limits", {{"max_stdio_children", 1}}}}));
    std::atomic<bool> sampling{true};
    std::atomic<std::int64_t> most_children{0};
    std::thread sampler([&] {
        while (sampling) {
            most_children = std::max(most_children.load(), runner.gateway().metrics().stdio_children());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    auto client = connect_client(runner.url(), true);
    (void)call_tool(*client, "flap__crash");
    // Three restarts by the SDK, each exiting at once, then rebuilds with a growing pause.
    EXPECT_TRUE(GatewayRunner::wait_for([&] { return runner.logged("upstream_session_ended"); }));
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] {
            const auto logs = runner.logs();
            return std::count_if(logs.begin(), logs.end(), [](const std::string& line) {
                       return line.find("upstream_rebuild_scheduled") != std::string::npos;
                   }) >= 4;
        },
        std::chrono::seconds(60)));
    runner.stop();
    sampling = false;
    sampler.join();

    std::vector<std::int64_t> delays;
    std::size_t restarted = 0;
    for (const auto& line : runner.logs()) {
        const auto parsed = nlohmann::json::parse(line);
        if (parsed["event"] == "upstream_rebuild_scheduled") {
            delays.push_back(parsed["delay_ms"].get<std::int64_t>());
        } else if (parsed["event"] == "upstream_restarted") {
            ++restarted;
        }
    }
    ASSERT_GE(delays.size(), 4U);
    // 50 ms doubling to the 400 ms cap, each within a fifth either way.
    const std::vector<double> bases = {50, 100, 200, 400};
    for (std::size_t i = 0; i < bases.size(); ++i) {
        EXPECT_GE(delays[i], bases[i] * 0.8 - 1) << i;
        EXPECT_LE(delays[i], std::min(bases[i] * 1.2, 400.0) + 1) << i;
    }
    EXPECT_GE(restarted, 3U);
    EXPECT_LE(most_children.load(), 1);
    EXPECT_GE(most_children.load(), 1);
    const auto restarts = runner.gateway().metrics().upstream("flap").restarts.load();
    EXPECT_EQ(restarts + 1, count_lines(starts)) << "every start after the first is counted";
}

TEST(EmptyKinds, AreStillDeclared) {
    FixtureOptions options;
    options.prompts_and_resources = false;
    HttpFixture upstream(options);
    GatewayRunner runner(test_config({{"web", http_upstream(upstream.url(), "modern")}}));
    for (const bool modern : {true, false}) {
        auto client =
            std::make_unique<mcp::Client>(mcp::Endpoint::http(runner.url()), client_options(modern));
        const auto connected = client->sync().connect("junction-test", "1.0");
        EXPECT_TRUE(connected.capabilities.tools.has_value());
        EXPECT_TRUE(connected.capabilities.prompts.has_value());
        EXPECT_TRUE(connected.capabilities.resources.has_value());
        EXPECT_TRUE(client->sync().list_prompts().prompts.empty());
        EXPECT_TRUE(client->sync().list_resources().resources.empty());
        EXPECT_FALSE(client->sync().list_tools().tools.empty());
    }
}

}  // namespace
}  // namespace junction::test
