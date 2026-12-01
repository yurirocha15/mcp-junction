#include "test_helpers.hpp"
#include "test_issuer.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

namespace junction::test {
namespace {

const std::string g_RESOURCE = "http://127.0.0.1/mcp";

nlohmann::json oauth_settings(const TestIssuer& issuer,
                              const nlohmann::json& extra = nlohmann::json::object()) {
    nlohmann::json oauth = {{"resource", g_RESOURCE}, {"issuer", issuer.issuer()}};
    oauth.merge_patch(extra);
    return oauth;
}

nlohmann::json oauth_config(const std::string& upstream_url, const TestIssuer& issuer,
                            const nlohmann::json& extra = nlohmann::json::object()) {
    auto config = test_config({{"web", http_upstream(upstream_url, "modern")}});
    config["auth"] = {{"oauth", oauth_settings(issuer, extra)}};
    return config;
}

ClientSetup bearer(const std::string& token) {
    ClientSetup setup;
    setup.bearer_token = token;
    return setup;
}

/// A tools/call POSTed with @p token, for tests that read the status and headers.
HttpResult post_with(const GatewayRunner& runner, const std::string& token) {
    const auto body =
        modern_request(1, "tools/call", {{"name", "web__echo"}, {"arguments", {{"text", "x"}}}});
    auto headers = modern_headers(body);
    headers.emplace_back("Authorization", "Bearer " + token);
    return http_request(runner.port(), "POST", "/mcp", headers, body.dump());
}

std::string header_of(const HttpResult& result, const std::string& name) {
    const auto it = result.headers.find(name);
    return it == result.headers.end() ? std::string() : it->second;
}

TEST(ClientOAuth, AcceptsTokensOfEveryKeyTypeAndNamesTheirSubject) {
    HttpFixture upstream;
    TestIssuer issuer;
    const std::vector<SigningKey> keys = {
        make_signing_key("rsa", "RS256"), make_signing_key("pss", "PS256"),
        make_signing_key("ec", "ES256"), make_signing_key("ed", "EdDSA")};
    issuer.publish(keys);
    GatewayRunner runner(oauth_config(upstream.url(), issuer));
    for (const bool modern : {true, false}) {
        for (const auto& key : keys) {
            SCOPED_TRACE(key.algorithm +
                         (modern ? " from a 2026-07-28 client" : " from a legacy client"));
            const auto token = TestIssuer::sign(key, issuer.claims(g_RESOURCE, "user-" + key.id));
            auto client = connect_client(runner.url(), modern, bearer(token));
            EXPECT_EQ(call_tool(*client, "web__echo", {{"text", key.id}}).text, key.id);
            EXPECT_TRUE(runner.logged("\"principal\":\"oauth:user-" + key.id + "\""));
        }
    }
    // One fetch serves every key, and accepted tokens are not checked against the keys again.
    EXPECT_EQ(issuer.key_fetches(), 1U);
    const auto metrics = metrics_text(runner);
    EXPECT_EQ(metric_value(metrics, R"(junction_oauth_key_fetches_total{result="done"})"), 1);
    EXPECT_EQ(metric_value(metrics, "junction_auth_failures_total"), 0);
    for (const auto& line : runner.logs()) {
        EXPECT_EQ(line.find("eyJ"), std::string::npos) << "a token reached the log: " << line;
    }
}

TEST(ClientOAuth, RefusesTokensThatFailACheck) {
    HttpFixture upstream;
    TestIssuer issuer;
    const auto key = make_signing_key("main", "RS256");
    const auto impostor = make_signing_key("main", "RS256");
    issuer.publish({key});
    GatewayRunner runner(oauth_config(upstream.url(), issuer));
    const auto valid = issuer.claims(g_RESOURCE, "alice");
    const auto with = [&valid](const char* name, nlohmann::json value) {
        auto claims = valid;
        claims[name] = std::move(value);
        return claims;
    };
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    auto without_exp = valid;
    without_exp.erase("exp");
    auto tampered = TestIssuer::sign(key, valid);
    const auto signature_start = tampered.rfind('.') + 1;
    tampered[signature_start + 5] = tampered[signature_start + 5] == 'A' ? 'B' : 'A';
    const auto unsigned_token =
        base64url(R"({"alg":"none","typ":"at+jwt"})") + "." + base64url(valid.dump()) + ".";
    auto other_key_id = key;
    other_key_id.id = "unknown";

    const std::vector<std::pair<std::string, std::string>> cases = {
        {"expired", TestIssuer::sign(key, with("exp", now - 120))},
        {"not yet valid", TestIssuer::sign(key, with("nbf", now + 600))},
        {"another issuer", TestIssuer::sign(key, with("iss", "http://127.0.0.1:1"))},
        {"another audience", TestIssuer::sign(key, with("aud", "http://127.0.0.1/other"))},
        {"no exp", TestIssuer::sign(key, without_exp)},
        {"no principal", TestIssuer::sign(key, with("sub", ""))},
        {"plain JWT type", TestIssuer::sign(key, valid, "JWT")},
        {"another key", TestIssuer::sign(impostor, valid)},
        {"tampered", tampered},
        {"unsigned", unsigned_token},
        {"not a JWT", "not-a-jwt-at-all-0123456789"},
    };
    for (const auto& [name, token] : cases) {
        EXPECT_TRUE(connect_fails(runner.url(), bearer(token))) << name;
    }
    const auto refused = post_with(runner, TestIssuer::sign(key, with("aud", "http://127.0.0.1/x")));
    EXPECT_EQ(refused.status, 401U);
    EXPECT_NE(
        header_of(refused, "www-authenticate")
            .find(R"(resource_metadata="http://127.0.0.1/.well-known/oauth-protected-resource/mcp")"),
        std::string::npos)
        << header_of(refused, "www-authenticate");
    EXPECT_TRUE(runner.logged("the token is not issued for this gateway's audience"));
    EXPECT_TRUE(runner.logged("the token's algorithm is not accepted"));
    EXPECT_TRUE(runner.logged("the token's type is not accepted"));
    EXPECT_TRUE(runner.logged("the token has no exp claim"));
    // Only a key ID the keys lack fetches them again, once per request.
    EXPECT_EQ(issuer.key_fetches(), 1U);
    EXPECT_EQ(post_with(runner, TestIssuer::sign(other_key_id, valid)).status, 401U);
    EXPECT_EQ(issuer.key_fetches(), 2U);
    EXPECT_TRUE(runner.logged("no key of the issuer has the token's key ID"));
    auto client = connect_client(runner.url(), true, bearer(TestIssuer::sign(key, valid)));
    EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "ok"}}).text, "ok");
}

TEST(ClientOAuth, FetchesRotatedKeysForANewKeyIdAtMostTenTimesAMinute) {
    HttpFixture upstream;
    TestIssuer issuer;
    const auto first = make_signing_key("first", "ES256");
    const auto second = make_signing_key("second", "ES256");
    issuer.publish({first});
    GatewayRunner runner(oauth_config(upstream.url(), issuer));
    const auto first_token = TestIssuer::sign(first, issuer.claims(g_RESOURCE, "alice"));
    for (int i = 0; i < 5; ++i) {
        auto client = connect_client(runner.url(), true, bearer(first_token));
        EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "a"}}).text, "a");
    }
    EXPECT_EQ(issuer.key_fetches(), 1U);

    issuer.publish({first, second});
    auto rotated = connect_client(runner.url(), true,
                                  bearer(TestIssuer::sign(second, issuer.claims(g_RESOURCE, "bob"))));
    EXPECT_EQ(call_tool(*rotated, "web__echo", {{"text", "b"}}).text, "b");
    EXPECT_EQ(issuer.key_fetches(), 2U);
    // Each unknown key ID fetches the keys again, until ten fetches started within the minute.
    for (int i = 0; i < 12; ++i) {
        auto unknown = first;
        unknown.id = "unknown-" + std::to_string(i);
        EXPECT_EQ(post_with(runner, TestIssuer::sign(unknown, issuer.claims(g_RESOURCE, "c"))).status,
                  401U);
    }
    EXPECT_EQ(issuer.key_fetches(), 10U);
    EXPECT_EQ(call_tool(*rotated, "web__echo", {{"text", "c"}}).text, "c");
}

TEST(ClientOAuth, AnswersServerErrorWhileTheIssuersKeysCannotBeFetched) {
    HttpFixture upstream;
    TestIssuer issuer;
    const auto key = make_signing_key("main", "EdDSA");
    issuer.publish({key});
    issuer.set_failing(true);
    GatewayRunner runner(oauth_config(upstream.url(), issuer));
    const auto token = TestIssuer::sign(key, issuer.claims(g_RESOURCE, "alice"));
    const auto unavailable = post_with(runner, token);
    EXPECT_EQ(unavailable.status, 500U) << unavailable.body;
    EXPECT_TRUE(header_of(unavailable, "www-authenticate").empty());
    EXPECT_TRUE(runner.logged("oauth_keys_failed"));

    issuer.set_failing(false);
    // A failed fetch is tried again after a few seconds.
    EXPECT_TRUE(GatewayRunner::wait_for([&] { return post_with(runner, token).status == 200; },
                                        std::chrono::seconds(15)));
    const auto metrics = metrics_text(runner);
    EXPECT_GE(metric_value(metrics, R"(junction_oauth_key_fetches_total{result="failed"})"), 1);
    EXPECT_EQ(metric_value(metrics, R"(junction_oauth_key_fetches_total{result="done"})"), 1);

    // With keys held, an issuer that fails again leaves known tokens accepted and refuses an
    // unknown key ID with 401.
    issuer.set_failing(true);
    EXPECT_EQ(post_with(runner, token).status, 200U);
    auto other = key;
    other.id = "other";
    EXPECT_EQ(post_with(runner, TestIssuer::sign(other, issuer.claims(g_RESOURCE, "bob"))).status,
              401U);
}

TEST(ClientOAuth, RequiresConfiguredScopesAndPublishesTheResourceMetadata) {
    HttpFixture upstream;
    TestIssuer issuer;
    const auto key = make_signing_key("main", "RS256");
    issuer.publish({key});
    GatewayRunner runner(oauth_config(
        upstream.url(), issuer,
        {{"required_scopes", {"mcp:call"}}, {"scopes_supported", {"mcp:call", "mcp:admin"}}}));

    auto without = issuer.claims(g_RESOURCE, "alice");
    const auto missing = post_with(runner, TestIssuer::sign(key, without));
    EXPECT_EQ(missing.status, 403U);
    const auto challenge = header_of(missing, "www-authenticate");
    EXPECT_NE(challenge.find(R"(error="insufficient_scope")"), std::string::npos) << challenge;
    EXPECT_NE(challenge.find(R"(scope="mcp:call")"), std::string::npos) << challenge;

    auto as_string = without;
    as_string["scope"] = "profile mcp:call";
    auto as_list = without;
    as_list["scp"] = {"mcp:call"};
    for (const auto& claims : {as_string, as_list}) {
        auto client = connect_client(runner.url(), true, bearer(TestIssuer::sign(key, claims)));
        EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "s"}}).text, "s");
    }

    const auto metadata =
        http_request(runner.port(), "GET", "/.well-known/oauth-protected-resource/mcp");
    ASSERT_EQ(metadata.status, 200U) << metadata.body;
    const auto document = nlohmann::json::parse(metadata.body);
    EXPECT_EQ(document["resource"], g_RESOURCE);
    EXPECT_EQ(document["authorization_servers"], nlohmann::json::array({issuer.issuer()}));
    EXPECT_EQ(document["scopes_supported"], nlohmann::json::array({"mcp:call", "mcp:admin"}));
}

TEST(ClientOAuth, ConfiguredTokensServeBesideAccessTokensAndReloadLive) {
    HttpFixture upstream;
    TestIssuer issuer;
    const auto key = make_signing_key("main", "ES256");
    issuer.publish({key});
    const std::string first = "ops-token-0123456789abcdef";
    const std::string second = "ops-token-fedcba9876543210";
    auto config = oauth_config(upstream.url(), issuer, {{"required_scopes", {"mcp:call"}}});
    config["auth"]["tokens"] = {{{"principal", "ops"}, {"token", first}}};
    GatewayRunner runner(config);
    auto claims = issuer.claims(g_RESOURCE, "alice");
    claims["scope"] = "mcp:call";
    const auto access = TestIssuer::sign(key, claims);

    auto ops = connect_client(runner.url(), true, bearer(first));
    EXPECT_EQ(call_tool(*ops, "web__echo", {{"text", "o"}}).text, "o");
    EXPECT_TRUE(runner.logged(R"("principal":"ops")"));
    auto user = connect_client(runner.url(), true, bearer(access));
    EXPECT_EQ(call_tool(*user, "web__echo", {{"text", "u"}}).text, "u");
    EXPECT_TRUE(runner.logged(R"("principal":"oauth:alice")"));

    auto next = config;
    next["auth"]["tokens"][0]["token"] = second;
    const auto applied = runner.gateway().reload(parse_config(next, "test-config.json"));
    ASSERT_TRUE(applied.applied) << applied.error;
    EXPECT_EQ(applied.changes.live, std::vector<std::string>{"auth.tokens"});
    EXPECT_TRUE(connect_fails(runner.url(), bearer(first)));
    auto renewed = connect_client(runner.url(), true, bearer(second));
    EXPECT_EQ(call_tool(*renewed, "web__echo", {{"text", "r"}}).text, "r");
    auto still = connect_client(runner.url(), true, bearer(access));
    EXPECT_EQ(call_tool(*still, "web__echo", {{"text", "a"}}).text, "a");

    next["auth"]["oauth"]["leeway_seconds"] = 5;
    const auto refused = runner.gateway().reload(parse_config(next, "test-config.json"));
    EXPECT_FALSE(refused.applied);
    EXPECT_EQ(refused.changes.restart, std::vector<std::string>{"auth.oauth"});
}

TEST(ClientOAuth, FindsTheKeysThroughOpenIdDiscoveryOrAConfiguredJwksUri) {
    HttpFixture upstream;
    for (const auto metadata : {TestIssuer::Metadata::eOpenId, TestIssuer::Metadata::eNone}) {
        TestIssuer issuer(metadata);
        const auto key = make_signing_key("main", "PS256");
        issuer.publish({key});
        const auto extra = metadata == TestIssuer::Metadata::eNone
                               ? nlohmann::json{{"jwks_uri", issuer.jwks_uri()}}
                               : nlohmann::json::object();
        GatewayRunner runner(oauth_config(upstream.url(), issuer, extra));
        auto client = connect_client(runner.url(), true,
                                     bearer(TestIssuer::sign(key, issuer.claims(g_RESOURCE, "a"))));
        EXPECT_EQ(call_tool(*client, "web__echo", {{"text", "d"}}).text, "d");
        EXPECT_EQ(issuer.key_fetches(), 1U);
    }

    // Metadata that names another issuer is not used.
    TestIssuer foreign(TestIssuer::Metadata::eOtherIssuer);
    const auto key = make_signing_key("main", "RS256");
    foreign.publish({key});
    GatewayRunner runner(oauth_config(upstream.url(), foreign));
    EXPECT_EQ(post_with(runner, TestIssuer::sign(key, foreign.claims(g_RESOURCE, "a"))).status, 500U);
    EXPECT_EQ(foreign.key_fetches(), 0U);
    EXPECT_TRUE(runner.logged("it names another issuer"));
}

}  // namespace
}  // namespace junction::test
