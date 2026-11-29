#include "test_helpers.hpp"

#include <gtest/gtest.h>

#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>

namespace junction::test {
namespace {

std::size_t count_logged(const GatewayRunner& runner, const std::string& text) {
    const auto lines = runner.logs();
    return static_cast<std::size_t>(std::count_if(
        lines.begin(), lines.end(),
        [&text](const std::string& line) { return line.find(text) != std::string::npos; }));
}

TEST(ConfigReload, AppliesTokensLimitsTimeoutAndLogLevelWhileServing) {
    HttpFixture upstream;
    const std::string first = "first-token-0123456789abcdef";
    const std::string second = "second-token-0123456789abcdef";
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["auth"] = {{"tokens", {{{"principal", "ops"}, {"token", first}}}}};
    GatewayRunner runner(config);
    ClientSetup old_token;
    old_token.bearer_token = first;
    ClientSetup new_token;
    new_token.bearer_token = second;
    auto before = connect_client(runner.url(), true, old_token);
    auto session = connect_client(runner.url(), false, old_token);
    EXPECT_EQ(call_tool(*before, "web__slow", {{"ms", 1500}}).text, "done");
    EXPECT_EQ(call_tool(*session, "web__echo", {{"text", "x"}}).text, "x");

    auto next = config;
    next["auth"]["tokens"][0]["token"] = second;
    next["limits"]["call_timeout_ms"] = 1000;
    next["upstreams"]["web"]["max_inflight"] = 1;
    const auto applied = runner.gateway().reload(parse_config(next, "test-config.json"));
    ASSERT_TRUE(applied.applied) << applied.error;
    EXPECT_TRUE(applied.changes.restart.empty());
    EXPECT_EQ(applied.changes.live, (std::vector<std::string>{"auth.tokens", "limits.call_timeout_ms",
                                                              "upstreams.web.max_inflight"}));
    EXPECT_TRUE(runner.logged(
        R"("changed":["auth.tokens","limits.call_timeout_ms","upstreams.web.max_inflight"])"));

    // The old token is refused from now on: on a new connection, on one opened before, and in a
    // session opened with it.
    EXPECT_TRUE(connect_fails(runner.url(), old_token));
    const auto revoked = call_tool(*before, "web__echo", {{"text", "x"}});
    EXPECT_TRUE(revoked.threw || revoked.is_error) << revoked.text;
    const auto revoked_session = call_tool(*session, "web__echo", {{"text", "x"}});
    EXPECT_TRUE(revoked_session.threw || revoked_session.is_error) << revoked_session.text;

    auto client = connect_client(runner.url(), true, new_token);
    auto other = connect_client(runner.url(), true, new_token);
    auto blocked = std::async(std::launch::async,
                              [&client] { return call_tool(*client, "web__slow", {{"ms", 3000}}); });
    ASSERT_TRUE(GatewayRunner::wait_for([&] { return upstream.state().slow_started.load() == 2; }));
    const auto busy = call_tool(*other, "web__echo", {{"text", "x"}});
    EXPECT_TRUE(busy.is_error);
    EXPECT_EQ(busy.text, "upstream busy: the limit of 1 calls in flight to this upstream is reached");
    const auto timed_out = blocked.get();
    EXPECT_TRUE(timed_out.is_error);
    EXPECT_EQ(timed_out.text, "upstream timed out: no answer within 1000 ms");

    const std::string served = R"("outcome":"ok")";
    EXPECT_EQ(call_tool(*other, "web__echo", {{"text", "logged"}}).text, "logged");
    const auto logged_calls = count_logged(runner, served);
    EXPECT_GT(logged_calls, 0U);
    next["log_level"] = "warn";
    ASSERT_TRUE(runner.gateway().reload(parse_config(next, "test-config.json")).applied);
    EXPECT_EQ(call_tool(*other, "web__echo", {{"text", "quiet"}}).text, "quiet");
    EXPECT_EQ(count_logged(runner, served), logged_calls) << "a call was logged at info after warn";

    const auto metrics = metrics_text(runner);
    EXPECT_EQ(metric_value(metrics, R"(junction_config_reloads_total{result="applied"})"), 2);
    EXPECT_EQ(metric_value(metrics, R"(junction_config_reloads_total{result="refused"})"), 0);
    for (const auto& line : runner.logs()) {
        EXPECT_EQ(line.find(first), std::string::npos) << line;
        EXPECT_EQ(line.find(second), std::string::npos) << line;
    }
}

TEST(ConfigReload, RefusesAWholeFileThatNeedsARestartAndKeepsServing) {
    HttpFixture upstream;
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    GatewayRunner runner(config);
    auto client = connect_client(runner.url(), true);

    auto next = config;
    next["listen"]["port"] = free_port();
    next["limits"]["call_timeout_ms"] = 100;
    const auto refused = runner.gateway().reload(parse_config(next, "test-config.json"));
    EXPECT_FALSE(refused.applied);
    EXPECT_EQ(refused.error, "the file changes settings that take a restart");
    EXPECT_EQ(refused.changes.restart, std::vector<std::string>{"listen.port"});
    EXPECT_EQ(refused.changes.live, std::vector<std::string>{"limits.call_timeout_ms"});
    EXPECT_TRUE(runner.logged(R"("restart_required":["listen.port"])"));
    EXPECT_EQ(call_tool(*client, "web__slow", {{"ms", 300}}).text, "done")
        << "a refused file's call timeout was applied";

    const auto path = std::filesystem::path(test_dir()) / "broken.json";
    std::ofstream(path) << "{ \"upstreams\": ";
    ::chmod(path.c_str(), 0600);
    const auto broken = runner.gateway().reload_file(path);
    EXPECT_FALSE(broken.applied);
    EXPECT_NE(broken.error.find(path.string()), std::string::npos) << broken.error;

    const auto metrics = metrics_text(runner);
    EXPECT_EQ(metric_value(metrics, R"(junction_config_reloads_total{result="applied"})"), 0);
    EXPECT_EQ(metric_value(metrics, R"(junction_config_reloads_total{result="refused"})"), 2);
    EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "still"}}).text, "still");
}

}  // namespace
}  // namespace junction::test
