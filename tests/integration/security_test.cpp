#include "test_helpers.hpp"
#include "test_pki.hpp"
#include "uri_codec.hpp"

#include <mcp/client/error.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <future>
#include <set>
#include <sstream>
#include <thread>

namespace junction::test {
namespace {

#if defined(__linux__) && JUNCTION_MEMORY_BOUNDS
/// The resident memory of this process, in bytes.
std::size_t resident_bytes() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            return std::stoull(line.substr(6)) * 1024;
        }
    }
    return 0;
}
#endif

TEST(OriginAndHost, DisallowedRequestsReachNoUpstream) {
    HttpFixture upstream;
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["listen"]["allowed_origins"] = {"https://app.example"};
    GatewayRunner runner(config);
    const auto body =
        modern_request(1, "tools/call", {{"name", "web__echo"}, {"arguments", {{"text", "hi"}}}});

    const auto allowed = http_request(runner.port(), "POST", "/mcp", modern_headers(body), body.dump());
    EXPECT_EQ(allowed.status, 200U) << allowed.body;
    EXPECT_EQ(upstream.state().echoes.load(), 1U);

    auto with_origin = modern_headers(body);
    with_origin.emplace_back("Origin", "https://app.example");
    EXPECT_EQ(http_request(runner.port(), "POST", "/mcp", with_origin, body.dump()).status, 200U);
    EXPECT_EQ(upstream.state().echoes.load(), 2U);

    auto foreign_origin = modern_headers(body);
    foreign_origin.emplace_back("Origin", "https://elsewhere.example");
    EXPECT_EQ(http_request(runner.port(), "POST", "/mcp", foreign_origin, body.dump()).status, 403U);

    auto foreign_host = modern_headers(body);
    foreign_host.emplace_back("Host", "elsewhere.example");
    const auto refused = http_request(runner.port(), "POST", "/mcp", foreign_host, body.dump());
    EXPECT_GE(refused.status, 400U) << refused.body;
    EXPECT_EQ(upstream.state().echoes.load(), 2U) << "a refused request reached the upstream";
}

TEST(Redirects, AreNotFollowed) {
    ScriptedUpstream target;
    const std::string target_url = target.url();
    ScriptedUpstream redirecting(
        [target_url](const nlohmann::json& message) -> std::optional<ScriptedReply> {
            if (message.value("method", "") == "tools/call") {
                ScriptedReply reply;
                reply.status = 307;
                reply.content_type = "text/plain";
                reply.body = "moved";
                reply.headers.emplace_back("Location", target_url);
                return reply;
            }
            return std::nullopt;
        });
    GatewayRunner runner(test_config({{"moved", http_upstream(redirecting.url(), "modern")}}));
    auto client = connect_client(runner.url(), true);
    const auto outcome = call_tool(*client, "moved__echo", {{"text", "x"}});
    EXPECT_TRUE(outcome.is_error) << outcome.text;
    EXPECT_EQ(outcome.text.rfind("upstream", 0), 0U) << outcome.text;
    EXPECT_EQ(target.requests("tools/call"), 0U) << "the redirect was followed";
    EXPECT_EQ(target.requests("server/discover"), 0U);
}

TEST(Credentials, NeverAppearInOutput) {
    const std::string secret = "planted-secret-0123456789";
    ScriptedUpstream leaking([secret](const nlohmann::json& message) -> std::optional<ScriptedReply> {
        if (message.value("method", "") == "tools/call") {
            if (message["params"]["name"] == "echo") {
                return ScriptedUpstream::error(message, -32000, "token " + secret + " was refused");
            }
        }
        return std::nullopt;
    });
    const EnvLookup env = [secret](const std::string& name) -> std::optional<std::string> {
        if (name == "JUNCTION_TEST_TOKEN") {
            return secret;
        }
        return process_env(name);
    };
    auto config = test_config(
        {{"local",
          stdio_upstream({}, "legacy",
                         {{"env", {{"API_TOKEN", "${JUNCTION_TEST_TOKEN}"}}}, {"stderr", "log"}})},
         {"leak", http_upstream(leaking.url(), "modern")}});
    GatewayRunner runner(config, true, env);
    auto client = connect_client(runner.url(), true);

    // The launched server has the secret; what it writes to standard error is logged cleaned.
    EXPECT_FALSE(call_tool(*client, "local__say_env", {{"name", "API_TOKEN"}}).is_error);
    EXPECT_TRUE(GatewayRunner::wait_for([&] { return runner.logged("upstream_stderr"); }));
    // An upstream error and an upstream result that hold it.
    const auto error = call_tool(*client, "leak__echo", {{"text", "x"}});
    EXPECT_TRUE(error.is_error);
    EXPECT_EQ(error.text.find(secret), std::string::npos) << error.text;
    EXPECT_NE(error.text.find("[redacted]"), std::string::npos) << error.text;
    const auto echoed = call_tool(*client, "local__echo", {{"text", "it is " + secret}});
    EXPECT_FALSE(echoed.is_error);
    EXPECT_EQ(echoed.text.find(secret), std::string::npos) << echoed.text;
    const auto env_names = call_tool(*client, "local__env");
    EXPECT_NE(env_names.text.find("API_TOKEN"), std::string::npos) << "the server got its variable";

    for (const auto& line : runner.logs()) {
        EXPECT_EQ(line.find(secret), std::string::npos) << line;
    }
    EXPECT_EQ(metrics_text(runner).find(secret), std::string::npos);
    EXPECT_EQ(http_request(runner.admin_port(), "GET", "/readyz").body.find(secret), std::string::npos);
}

TEST(OversizeResultStdio, RestartsOnlyThatUpstream) {
    HttpFixture other;
    auto config = test_config({{"local", stdio_upstream({}, "legacy", {{"max_restarts", 3}})},
                               {"web", http_upstream(other.url(), "modern")}});
    config["limits"]["max_result_bytes"] = 64 * 1024;
    GatewayRunner runner(config);
    auto client = connect_client(runner.url(), true);
    EXPECT_FALSE(call_tool(*client, "local__blob", {{"bytes", 1000}}).is_error);

    auto in_flight = std::async(std::launch::async, [&] {
        auto slow_client = connect_client(runner.url(), true);
        return call_tool(*slow_client, "local__slow", {{"ms", 5000}});
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto oversize = call_tool(*client, "local__blob", {{"bytes", 1024 * 1024}});
    EXPECT_TRUE(oversize.is_error);
    EXPECT_EQ(oversize.text.rfind("upstream unavailable", 0), 0U) << oversize.text;
    const auto other_call = in_flight.get();
    EXPECT_TRUE(other_call.is_error) << "the call in flight to the restarted upstream fails";
    EXPECT_EQ(other_call.text.rfind("upstream unavailable", 0), 0U) << other_call.text;

    EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "fine"}}).text, "fine");
    EXPECT_TRUE(GatewayRunner::wait_for(
        [&] { return runner.gateway().metrics().rejected(Rejection::eTooLarge) == 1; }));
    EXPECT_TRUE(GatewayRunner::wait_for([&] {
        const auto outcome = call_tool(*client, "local__echo", {{"text", "back"}});
        return !outcome.is_error && outcome.text == "back";
    }));
    EXPECT_TRUE(runner.logged("upstream_message_too_large"));
}

TEST(ResultSanitising, HoldsForEveryEraPair) {
    FixtureOptions modern_only;
    modern_only.legacy = false;
    HttpFixture modern(modern_only);
    FixtureOptions legacy_only;
    legacy_only.modern = false;
    HttpFixture legacy(legacy_only);
    GatewayRunner runner(test_config({{"mod", http_upstream(modern.url(), "modern")},
                                      {"leg", http_upstream(legacy.url(), "legacy")}}));
    for (const bool downstream_modern : {true, false}) {
        auto client = connect_client(runner.url(), downstream_modern);
        for (const char* upstream : {"mod", "leg"}) {
            nlohmann::json params = {{"name", std::string(upstream) + "__sentinel"},
                                     {"arguments", nlohmann::json::object()}};
            const auto result = client->sync().send_request("tools/call", params);
            const std::string text = result.dump();
            EXPECT_EQ(text.find("987654"), std::string::npos) << text;
            EXPECT_EQ(text.find("sentinel-upstream"), std::string::npos) << text;
            EXPECT_EQ(text.find("public"), std::string::npos) << text;
            EXPECT_FALSE(result.contains("ttlMs")) << text;
            EXPECT_FALSE(result.contains("cacheScope")) << text;
            ASSERT_TRUE(result.contains("_meta")) << text;
            EXPECT_EQ(result["_meta"].value("fixture/keep", ""), "kept");
            const auto server_info = result["_meta"].find("io.modelcontextprotocol/serverInfo");
            if (server_info != result["_meta"].end()) {
                EXPECT_EQ(server_info->value("name", ""), "mcp-junction");
            }
        }
        const auto list = client->sync().send_request("tools/list", nlohmann::json::object());
        if (downstream_modern) {
            EXPECT_EQ(list.value("cacheScope", ""), "private") << list.dump().substr(0, 200);
            EXPECT_EQ(list.value("ttlMs", -1), 0);
        } else {
            EXPECT_FALSE(list.contains("cacheScope"));
        }
    }
}

TEST(ChildEnvironment, OnlyOwnAndAllowlistedNames) {
    ::setenv("JUNCTION_PLANTED_VARIABLE", "planted", 1);
    GatewayRunner runner(
        test_config({{"a", stdio_upstream({}, "legacy", {{"env", {{"SECRET_A", "value-of-a"}}}})},
                     {"b", stdio_upstream({}, "legacy", {{"env", {{"OWN_B", "value-of-b"}}}})}}));
    ::unsetenv("JUNCTION_PLANTED_VARIABLE");
    auto client = connect_client(runner.url(), true);
    std::set<std::string> allowlist = {"PATH", "HOME", "LANG", "TZ"};
#ifdef __APPLE__
    // CoreFoundation sets this variable in the environment of a process that loads it.
    allowlist.insert("__CF_USER_TEXT_ENCODING");
#endif
    for (const auto& [upstream, own] :
         std::vector<std::pair<std::string, std::string>>{{"a", "SECRET_A"}, {"b", "OWN_B"}}) {
        const auto outcome = call_tool(*client, upstream + "__env");
        ASSERT_FALSE(outcome.is_error) << outcome.text;
        std::istringstream names(outcome.text);
        std::string name;
        std::set<std::string> seen;
        while (std::getline(names, name)) {
            if (!name.empty()) {
                seen.insert(name);
            }
        }
        EXPECT_TRUE(seen.contains(own)) << upstream;
        for (const auto& variable : seen) {
            EXPECT_TRUE(variable == own || allowlist.contains(variable))
                << upstream << " got " << variable;
        }
        EXPECT_FALSE(seen.contains("JUNCTION_PLANTED_VARIABLE"));
    }
}

TEST(InFlightCaps, RefuseInsteadOfQueueing) {
    HttpFixture upstream;
    {
        GatewayRunner runner(
            test_config({{"web", http_upstream(upstream.url(), "modern", {{"max_inflight", 4}})}}));
        std::vector<std::unique_ptr<mcp::Client>> clients;
        std::vector<std::future<CallOutcome>> blocked;
        for (int i = 0; i < 4; ++i) {
            clients.push_back(connect_client(runner.url(), true));
            blocked.push_back(std::async(std::launch::async, [&client = *clients.back()] {
                return call_tool(client, "web__slow", {{"ms", 3000}});
            }));
        }
        ASSERT_TRUE(GatewayRunner::wait_for([&] { return upstream.state().slow_started.load() == 4; }));
        auto client = connect_client(runner.url(), true);
        const auto started = std::chrono::steady_clock::now();
        const auto refused = call_tool(*client, "web__echo", {{"text", "x"}});
        const auto took = std::chrono::steady_clock::now() - started;
        EXPECT_TRUE(refused.is_error);
        EXPECT_EQ(refused.text.rfind("upstream busy", 0), 0U) << refused.text;
        EXPECT_LT(took, std::chrono::milliseconds(100));
        EXPECT_EQ(runner.gateway().metrics().rejected(Rejection::eBusy), 1U);
        EXPECT_EQ(upstream.state().echoes.load(), 0U) << "the refused call was queued";
#if defined(__linux__) && JUNCTION_MEMORY_BOUNDS
        for (int i = 0; i < 100; ++i) {
            (void)call_tool(*client, "web__echo", {{"text", "warm"}});
        }
        const auto before = resident_bytes();
        for (int i = 0; i < 1000; ++i) {
            ASSERT_TRUE(call_tool(*client, "web__echo", {{"text", "x"}}).is_error);
        }
        EXPECT_LT(resident_bytes(), before + 5 * 1024 * 1024);
#endif
        for (auto& call : blocked) {
            EXPECT_FALSE(call.get().is_error);
        }
        EXPECT_EQ(upstream.state().echoes.load(), 0U);
    }
    {
        HttpFixture second;
        auto config = test_config({{"web", http_upstream(upstream.url(), "modern")},
                                   {"two", http_upstream(second.url(), "modern")}});
        config["limits"]["max_inflight_calls"] = 4;
        GatewayRunner runner(config);
        std::vector<std::unique_ptr<mcp::Client>> clients;
        std::vector<std::future<CallOutcome>> blocked;
        const auto before = upstream.state().slow_started.load() + second.state().slow_started.load();
        for (int i = 0; i < 4; ++i) {
            clients.push_back(connect_client(runner.url(), true));
            const std::string tool = i % 2 == 0 ? "web__slow" : "two__slow";
            blocked.push_back(std::async(std::launch::async, [&client = *clients.back(), tool] {
                return call_tool(client, tool, {{"ms", 3000}});
            }));
        }
        ASSERT_TRUE(GatewayRunner::wait_for([&] {
            return upstream.state().slow_started.load() + second.state().slow_started.load() ==
                   before + 4;
        }));
        auto client = connect_client(runner.url(), true);
        const auto refused = call_tool(*client, "two__echo", {{"text", "x"}});
        EXPECT_TRUE(refused.is_error);
        EXPECT_EQ(refused.text.rfind("upstream busy", 0), 0U) << refused.text;
        EXPECT_NE(refused.text.find("gateway's limit"), std::string::npos) << refused.text;
        for (auto& call : blocked) {
            EXPECT_FALSE(call.get().is_error);
        }
    }
}

TEST(ResourceUri, UnmappedUriIsRefused) {
    HttpFixture upstream;
    GatewayRunner runner(test_config({{"web", http_upstream(upstream.url(), "modern")}}));
    auto client = connect_client(runner.url(), true);
    const auto reads_before = upstream.state().reads.load();
    for (const std::string uri :
         {encode_resource_uri("web", "fixture://doc/secret"), std::string("file:///etc/passwd"),
          std::string("fixture://doc/readme"), encode_resource_uri("other", "fixture://doc/readme"),
          std::string("mcpj://web/fixture%3a%2f%2fdoc%2freadme")}) {
        try {
            (void)client->sync().read_resource(uri);
            ADD_FAILURE() << uri << " was read";
        } catch (const mcp::McpError& error) {
            EXPECT_NE(error.code(), 0) << uri;
        }
    }
    EXPECT_EQ(upstream.state().reads.load(), reads_before) << "an unmapped URI reached the upstream";
    // A result's own URIs are mapped, never fetched.
    (void)client->sync().read_resource(encode_resource_uri("web", "fixture://doc/parts"));
    EXPECT_EQ(upstream.state().reads.load(), reads_before + 1);
}

/// Whether connecting to @p url with @p setup fails.
bool connect_fails(const std::string& url, const ClientSetup& setup) {
    try {
        (void)connect_client(url, true, setup);
        return false;
    } catch (const std::exception&) {
        return true;
    }
}

TEST(ListenTls, ClientsReachTheGatewayOverTlsOnly) {
    const auto pki = make_test_pki(test_dir() + "/pki-listen");
    HttpFixture upstream;
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["listen"]["tls"] = {{"certificate_file", pki.server_certificate},
                               {"key_file", pki.server_key}};
    GatewayRunner runner(config);
    const std::string url = "https://127.0.0.1:" + std::to_string(runner.port()) + "/mcp";
    for (const bool modern : {true, false}) {
        ClientSetup trusted;
        trusted.ca_file = pki.ca_file;
        auto client = connect_client(url, modern, trusted);
        EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "over tls"}}).text, "over tls");
    }
    ClientSetup other;
    other.ca_file = pki.other_ca_file;
    EXPECT_TRUE(connect_fails(url, other));
    EXPECT_TRUE(connect_fails("http://127.0.0.1:" + std::to_string(runner.port()) + "/mcp", {}));
}

TEST(ListenTls, ClientCertificatesAreRequiredWhenAuthoritiesAreSet) {
    const auto pki = make_test_pki(test_dir() + "/pki-mtls");
    HttpFixture upstream;
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["listen"]["tls"] = {{"certificate_file", pki.server_certificate},
                               {"key_file", pki.server_key},
                               {"client_ca_files", {pki.ca_file}}};
    GatewayRunner runner(config);
    const std::string url = "https://127.0.0.1:" + std::to_string(runner.port()) + "/mcp";
    ClientSetup anonymous;
    anonymous.ca_file = pki.ca_file;
    EXPECT_TRUE(connect_fails(url, anonymous));
    ClientSetup with_certificate = anonymous;
    with_certificate.certificate_file = pki.client_certificate;
    with_certificate.key_file = pki.client_key;
    auto client = connect_client(url, true, with_certificate);
    EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "mutual"}}).text, "mutual");
}

TEST(ClientTokens, OnlyConfiguredTokensAreServedAndNamedInTheLog) {
    HttpFixture upstream;
    const std::string alice = "alice-token-0123456789abcdef";
    const std::string bob = "bob-token-0123456789abcdef";
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["auth"] = {{"tokens",
                       {{{"principal", "alice"}, {"token", "${ALICE_TOKEN}"}},
                        {{"principal", "bob"}, {"token", bob}}}}};
    GatewayRunner runner(config, true, [&](const std::string& name) -> std::optional<std::string> {
        if (name == "ALICE_TOKEN") {
            return alice;
        }
        return process_env(name);
    });
    for (const bool modern : {true, false}) {
        EXPECT_TRUE(connect_fails(runner.url(), {}));
        ClientSetup wrong;
        wrong.bearer_token = "not-a-configured-token-at-all";
        EXPECT_TRUE(connect_fails(runner.url(), wrong));
        for (const auto& [principal, token] :
             std::vector<std::pair<std::string, std::string>>{{"alice", alice}, {"bob", bob}}) {
            ClientSetup setup;
            setup.bearer_token = token;
            auto client = connect_client(runner.url(), modern, setup);
            EXPECT_EQ(call_tool(*client, "web__echo", {{"text", principal}}).text, principal);
            EXPECT_TRUE(runner.logged("\"principal\":\"" + principal + "\""));
        }
    }
    // A request without a token is refused before any token is checked, so only the wrong
    // token of each round counts.
    EXPECT_EQ(metric_value(metrics_text(runner), "junction_auth_failures_total"), 2);
    for (const auto& line : runner.logs()) {
        EXPECT_EQ(line.find(alice), std::string::npos) << line;
        EXPECT_EQ(line.find(bob), std::string::npos) << line;
    }
}

TEST(UpstreamTls, HttpsServerIsTrustedThroughItsAuthority) {
    const auto pki = make_test_pki(test_dir() + "/pki-upstream");
    FixtureOptions secure;
    secure.tls_certificate = pki.server_certificate;
    secure.tls_key = pki.server_key;
    HttpFixture upstream(secure);
    ASSERT_EQ(upstream.url().rfind("https://", 0), 0U);
    {
        GatewayRunner runner(test_config(
            {{"web", http_upstream(upstream.url(), "modern", {{"tls", {{"ca_files", {pki.ca_file}}}}})},
             {"named",
              http_upstream(upstream.url(), "legacy",
                            {{"tls", {{"ca_files", {pki.ca_file}}, {"server_name", "localhost"}}}})}}));
        auto client = connect_client(runner.url(), true);
        EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "secure"}}).text, "secure");
        EXPECT_EQ(call_tool(*client, "named__echo", {{"text", "named"}}).text, "named");
    }
    // Without the authority, and with a name the certificate does not hold, the server is not
    // trusted.
    GatewayRunner untrusted(test_config(
        {{"system", http_upstream(upstream.url(), "modern", {{"required", false}})},
         {"misnamed",
          http_upstream(upstream.url(), "modern",
                        {{"required", false},
                         {"tls", {{"ca_files", {pki.ca_file}}, {"server_name", "other.example"}}}})}}));
    const auto state = untrusted.gateway().readiness();
    EXPECT_FALSE(state["upstreams"]["system"]["listed"].get<bool>());
    EXPECT_FALSE(state["upstreams"]["misnamed"]["listed"].get<bool>());
    EXPECT_TRUE(untrusted.logged("upstream_start_failed"));
}

TEST(UpstreamTls, ClientCertificateReachesAServerThatAsksForOne) {
    const auto pki = make_test_pki(test_dir() + "/pki-upstream-mtls");
    FixtureOptions secure;
    secure.tls_certificate = pki.server_certificate;
    secure.tls_key = pki.server_key;
    secure.tls_client_ca = pki.ca_file;
    HttpFixture upstream(secure);
    GatewayRunner runner(test_config(
        {{"web", http_upstream(upstream.url(), "modern",
                               {{"tls",
                                 {{"ca_files", {pki.ca_file}},
                                  {"certificate_file", pki.client_certificate},
                                  {"key_file", pki.client_key}}}})},
         {"anonymous", http_upstream(upstream.url(), "modern",
                                     {{"required", false}, {"tls", {{"ca_files", {pki.ca_file}}}}})}}));
    auto client = connect_client(runner.url(), true);
    EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "mutual"}}).text, "mutual");
    EXPECT_FALSE(runner.gateway().readiness()["upstreams"]["anonymous"]["listed"].get<bool>());
}

TEST(UpstreamCredentials, BearerTokenIsSentAndNeverLogged) {
    const std::string token = "upstream-secret-token-0123456789";
    FixtureOptions guarded;
    guarded.bearer_token = token;
    HttpFixture upstream(guarded);
    GatewayRunner runner(
        test_config(
            {{"web", http_upstream(upstream.url(), "modern", {{"bearer_token", "${UP_TOKEN}"}})},
             {"wrong",
              http_upstream(upstream.url(), "legacy",
                            {{"required", false}, {"bearer_token", "a-different-token-0123456789"}})}}),
        true, [&](const std::string& name) -> std::optional<std::string> {
            if (name == "UP_TOKEN") {
                return token;
            }
            return process_env(name);
        });
    auto client = connect_client(runner.url(), false);
    EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "with a token"}}).text, "with a token");
    EXPECT_FALSE(runner.gateway().readiness()["upstreams"]["wrong"]["listed"].get<bool>());
    for (const auto& line : runner.logs()) {
        EXPECT_EQ(line.find(token), std::string::npos) << line;
        EXPECT_EQ(line.find("a-different-token"), std::string::npos) << line;
    }
}

}  // namespace
}  // namespace junction::test
