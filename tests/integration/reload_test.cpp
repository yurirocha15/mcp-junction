#include "test_helpers.hpp"
#include "test_pki.hpp"

#include <gtest/gtest.h>

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>

namespace junction::test {
namespace {

std::size_t count_logged(const GatewayRunner& runner, const std::string& text) {
    const auto lines = runner.logs();
    return static_cast<std::size_t>(std::count_if(
        lines.begin(), lines.end(),
        [&text](const std::string& line) { return line.find(text) != std::string::npos; }));
}

/// Two certificate authorities, each with a server certificate for 127.0.0.1, and the files the
/// gateway serves, reached through the link `current` as in a Kubernetes Secret volume.
struct RenewalFiles {
    explicit RenewalFiles(const std::string& name)
        : dir(std::filesystem::path(test_dir()) / name),
          first(make_test_pki((dir / "first").string())),
          second(make_test_pki((dir / "second").string())) {
        // A renewal written halfway: the second certificate with the first one's key.
        const auto mixed = dir / "mixed";
        std::filesystem::create_directories(mixed);
        const auto overwrite = std::filesystem::copy_options::overwrite_existing;
        std::filesystem::copy_file(second.server_certificate, mixed / "server.pem", overwrite);
        std::filesystem::copy_file(first.server_key, mixed / "server-key.pem", overwrite);
        serve("first");
    }

    /// Points `current` at the directory @p name at once, as the kubelet updates a Secret volume.
    void serve(const std::string& name) const {
        const auto staged = dir / "current.next";
        std::filesystem::remove(staged);
        std::filesystem::create_directory_symlink(name, staged);
        std::filesystem::rename(staged, dir / "current");
    }

    [[nodiscard]] nlohmann::json listen_tls() const {
        return {{"certificate_file", (dir / "current" / "server.pem").string()},
                {"key_file", (dir / "current" / "server-key.pem").string()}};
    }

    std::filesystem::path dir;
    TestPki first;
    TestPki second;
};

ClientSetup trusting(const TestPki& pki) {
    ClientSetup setup;
    setup.ca_file = pki.ca_file;
    return setup;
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

TEST(ListenTlsReload, ServesRenewedFilesToTheConnectionsAcceptedNext) {
    const RenewalFiles files("tls-renewal-reload");
    HttpFixture upstream;
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["listen"]["tls"] = files.listen_tls();
    GatewayRunner runner(config);
    const std::string url = "https://127.0.0.1:" + std::to_string(runner.port()) + "/mcp";
    auto before = connect_client(url, true, trusting(files.first));
    EXPECT_EQ(call_tool(*before, "web__echo", {{"text", "first"}}).text, "first");
    EXPECT_TRUE(connect_fails(url, trusting(files.second)));

    files.serve("mixed");
    const auto refused = runner.gateway().reload(parse_config(config, "test-config.json"));
    EXPECT_FALSE(refused.applied);
    EXPECT_NE(refused.error.find("listen.tls"), std::string::npos) << refused.error;
    EXPECT_FALSE(connect_fails(url, trusting(files.first)))
        << "a refused file replaced the certificate";

    files.serve("second");
    const auto applied = runner.gateway().reload(parse_config(config, "test-config.json"));
    ASSERT_TRUE(applied.applied) << applied.error;
    EXPECT_TRUE(applied.changes.live.empty());
    EXPECT_TRUE(runner.logged(R"("event":"tls_reloaded")"));
    auto after = connect_client(url, true, trusting(files.second));
    EXPECT_EQ(call_tool(*after, "web__echo", {{"text", "second"}}).text, "second");
    EXPECT_TRUE(connect_fails(url, trusting(files.first)));
    // A connection accepted before keeps the certificate it started with.
    EXPECT_EQ(call_tool(*before, "web__echo", {{"text", "kept"}}).text, "kept");

    // Client authorities apply to the connections accepted next too.
    auto next = config;
    next["listen"]["tls"]["client_ca_files"] = {files.second.ca_file};
    const auto mutual = runner.gateway().reload(parse_config(next, "test-config.json"));
    ASSERT_TRUE(mutual.applied) << mutual.error;
    EXPECT_EQ(mutual.changes.live, std::vector<std::string>{"listen.tls"});
    EXPECT_TRUE(connect_fails(url, trusting(files.second)));
    auto with_certificate = trusting(files.second);
    with_certificate.certificate_file = files.second.client_certificate;
    with_certificate.key_file = files.second.client_key;
    auto client = connect_client(url, true, with_certificate);
    EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "mutual"}}).text, "mutual");

    const auto metrics = metrics_text(runner);
    EXPECT_EQ(metric_value(metrics, R"(junction_tls_reloads_total{result="applied"})"), 2);
    EXPECT_EQ(metric_value(metrics, R"(junction_tls_reloads_total{result="refused"})"), 1);

    // The file check, which waits a minute between checks, does not hold up the shutdown.
    const auto stopping = std::chrono::steady_clock::now();
    runner.stop();
    EXPECT_LT(std::chrono::steady_clock::now() - stopping, std::chrono::seconds(10));
}

TEST(ListenTlsReload, ServesChangedFilesWithoutASignal) {
    const RenewalFiles files("tls-renewal-check");
    HttpFixture upstream;
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["listen"]["tls"] = files.listen_tls();
    config["listen"]["tls"]["check_interval_ms"] = 50;
    GatewayRunner runner(config);
    const std::string url = "https://127.0.0.1:" + std::to_string(runner.port()) + "/mcp";
    EXPECT_FALSE(connect_fails(url, trusting(files.first)));

    files.serve("mixed");
    ASSERT_TRUE(
        GatewayRunner::wait_for([&] { return runner.logged(R"("event":"tls_reload_refused")"); }));
    EXPECT_FALSE(connect_fails(url, trusting(files.first)));
    // The files written halfway are tried once, not again on each check while they stay.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const std::string refused = R"(junction_tls_reloads_total{result="refused"})";
    EXPECT_EQ(metric_value(metrics_text(runner), refused), 1);

    files.serve("second");
    ASSERT_TRUE(GatewayRunner::wait_for([&] { return !connect_fails(url, trusting(files.second)); }));
    EXPECT_TRUE(connect_fails(url, trusting(files.first)));
    const auto metrics = metrics_text(runner);
    EXPECT_EQ(metric_value(metrics, refused), 1);
    EXPECT_EQ(metric_value(metrics, R"(junction_tls_reloads_total{result="applied"})"), 1);
}

}  // namespace
}  // namespace junction::test
