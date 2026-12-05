#include "admission.hpp"
#include "circuit.hpp"
#include "config.hpp"
#include "log.hpp"
#include "naming.hpp"
#include "reload.hpp"
#include "test_helpers.hpp"
#include "tls.hpp"
#include "upstream.hpp"
#include "uri_codec.hpp"

#include <gtest/gtest.h>

#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <set>

namespace junction {
namespace {

using test::test_dir;

nlohmann::json one_upstream() { return {{"upstreams", {{"files", {{"command", {"server-files"}}}}}}}; }

EnvLookup fake_env(std::map<std::string, std::string> values) {
    return [values = std::move(values)](const std::string& name) -> std::optional<std::string> {
        const auto it = values.find(name);
        if (it == values.end()) {
            return std::nullopt;
        }
        return it->second;
    };
}

std::string write_private_file(const std::string& name, const std::string& text, mode_t mode = 0600) {
    const auto path = std::filesystem::path(test_dir()) / name;
    std::ofstream(path) << text;
    ::chmod(path.c_str(), mode);
    return path.string();
}

TEST(NameCodec, RoundTripsAndRejectsOverLongResult) {
    constexpr std::string_view g_ALPHABET =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.";
    std::mt19937 generator(20261128);
    std::uniform_int_distribution<std::size_t> length(1, 100);
    std::uniform_int_distribution<std::size_t> pick(0, g_ALPHABET.size() - 1);
    std::set<std::string> listed;
    for (int i = 0; i < 10000; ++i) {
        std::string name;
        const std::size_t size = length(generator);
        for (std::size_t c = 0; c < size; ++c) {
            name.push_back(g_ALPHABET[pick(generator)]);
        }
        if (i % 7 == 0) {
            name = "__" + name + "__x";
        }
        const auto joined = join_name("up-1", name);
        if (name.size() + 6 > g_MAX_NAME_LENGTH) {
            EXPECT_FALSE(joined) << name;
            continue;
        }
        ASSERT_TRUE(joined) << name;
        const auto split = split_name(*joined);
        ASSERT_TRUE(split) << *joined;
        EXPECT_EQ(split->upstream, "up-1");
        EXPECT_EQ(split->name, name);
        listed.insert(*joined);
    }
    EXPECT_GT(listed.size(), 9000U);

    // 4 + 2 + 123 = 129 characters: one past the limit.
    EXPECT_FALSE(join_name("abcd", std::string(123, 'n')));
    EXPECT_TRUE(join_name("abcd", std::string(122, 'n')));
    EXPECT_FALSE(join_name("files", "has space"));
    EXPECT_FALSE(join_name("files", ""));
    EXPECT_TRUE(join_name("files", "has space", NameRule::ePrompt));
    EXPECT_FALSE(join_name("files", "bell\a", NameRule::ePrompt));
    EXPECT_FALSE(is_valid_upstream_id("has_underscore"));
    EXPECT_FALSE(is_valid_upstream_id("Upper"));
    EXPECT_FALSE(is_valid_upstream_id(std::string(33, 'a')));
    EXPECT_TRUE(is_valid_upstream_id("files-2"));
    EXPECT_FALSE(split_name("no-separator"));
    EXPECT_FALSE(split_name("Bad__name"));
}

TEST(UriCodec, RoundTripsAndRefusesUnmappedUri) {
    const std::vector<std::string> originals = {"file:///etc/hosts", "https://example.com/a b?c=d&e#f",
                                                "db://x/%2F/../y",   std::string("\0\x01\xff", 3),
                                                "file:///{+path}",   "a:b:c"};
    for (const auto& original : originals) {
        const auto uri = encode_resource_uri("files", original);
        EXPECT_EQ(uri, "mcpj:files:" + original);
        const auto decoded = decode_resource_uri(uri);
        ASSERT_TRUE(decoded) << uri;
        EXPECT_EQ(decoded->upstream, "files");
        EXPECT_EQ(decoded->original, original);
    }
    EXPECT_FALSE(decode_resource_uri("file:///etc/hosts"));
    EXPECT_FALSE(decode_resource_uri("mcpj:Files:x"));
    EXPECT_FALSE(decode_resource_uri("mcpj:files"));
    EXPECT_FALSE(decode_resource_uri("mcpj:files:"));
    EXPECT_FALSE(decode_resource_uri("mcpj::x"));
    EXPECT_FALSE(decode_resource_uri("mcpj://files/x"));
}

TEST(ConfigSchema, ReportsFileAndKeyAndResolvesSecrets) {
    nlohmann::json document = one_upstream();
    document["upstreams"]["files"]["inherit_environment"] = true;
    try {
        (void)parse_config(document, "/etc/junction.json", fake_env({}));
        FAIL() << "an unknown key was accepted";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "upstreams.files.inherit_environment");
        EXPECT_NE(std::string(error.what()).find("/etc/junction.json"), std::string::npos);
        EXPECT_NE(std::string(error.what()).find("unknown key"), std::string::npos);
    }

    document = one_upstream();
    document["limits"] = {{"max_inflight_calls", "many"}};
    try {
        (void)parse_config(document, "a.json", fake_env({}));
        FAIL() << "a string was taken as a number";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "limits.max_inflight_calls");
    }

    const auto token_file = write_private_file("token", "file-secret-value\n");
    document = one_upstream();
    document["upstreams"]["files"]["env"] = {
        {"API_TOKEN", "${FILES_TOKEN}"}, {"OTHER", "file:" + token_file}, {"PLAIN", "plain-value"}};
    const Config config =
        parse_config(document, "a.json", fake_env({{"FILES_TOKEN", "env-secret-value"}}));
    ASSERT_EQ(config.upstreams.size(), 1U);
    EXPECT_EQ(config.upstreams[0].env.at("API_TOKEN"), "env-secret-value");
    EXPECT_EQ(config.upstreams[0].env.at("OTHER"), "file-secret-value");
    EXPECT_EQ(config.upstreams[0].env.at("PLAIN"), "plain-value");
    EXPECT_EQ(config.secrets, (std::vector<std::string>{"env-secret-value", "file-secret-value"}));

    try {
        (void)parse_config(document, "a.json", fake_env({}));
        FAIL() << "a missing secret was accepted";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "upstreams.files.env.API_TOKEN");
        EXPECT_NE(std::string(error.what()).find("FILES_TOKEN"), std::string::npos);
    }

    document = {{"upstreams", {{"web", {{"url", "ws://example.com/mcp"}}}}}};
    EXPECT_THROW((void)parse_config(document, "a.json", fake_env({})), ConfigError);
    document = {{"upstreams", {{"bad_id", {{"url", "http://127.0.0.1:1/mcp"}}}}}};
    EXPECT_THROW((void)parse_config(document, "a.json", fake_env({})), ConfigError);
    document = {{"upstreams", {{"both", {{"url", "http://127.0.0.1:1/mcp"}, {"command", {"x"}}}}}}};
    EXPECT_THROW((void)parse_config(document, "a.json", fake_env({})), ConfigError);
    EXPECT_THROW((void)parse_config({{"upstreams", nlohmann::json::object()}}, "a.json", fake_env({})),
                 ConfigError);
}

TEST(MemoryBudget, DefaultConfigLoadsAndBreakingConfigIsRefused) {
    const Config defaults = parse_config(one_upstream(), "a.json", fake_env({}));
    EXPECT_EQ(defaults.max_inflight_calls, 100U);
    EXPECT_DOUBLE_EQ(defaults.amplification, 3.0);
    EXPECT_EQ(defaults.response_cap_bytes(), 4 * g_MIB + 64 * g_KIB);
    EXPECT_EQ(defaults.clients_per_upstream, 8U);

    const auto with_inflight = [](std::size_t calls) {
        nlohmann::json document = one_upstream();
        document["limits"] = {{"max_inflight_calls", calls}};
        return document;
    };
    // With the message cap of the default max_result_bytes: 105 x 3 x 4.0625 MiB fits 1,280 MiB.
    EXPECT_NO_THROW((void)parse_config(with_inflight(105), "a.json", fake_env({})));
    try {
        (void)parse_config(with_inflight(106), "a.json", fake_env({}));
        FAIL() << "106 calls were accepted";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "limits.max_inflight_calls");
    }

    // The SDK's own limit of 16 MiB per message, without a configured cap.
    Config without_cap = defaults;
    without_cap.max_inflight_calls = 26;
    EXPECT_NO_THROW(check_memory_budget(without_cap, 16 * g_MIB));
    without_cap.max_inflight_calls = 27;
    EXPECT_THROW(check_memory_budget(without_cap, 16 * g_MIB), ConfigError);
    EXPECT_THROW(check_memory_budget(defaults, 16 * g_MIB), ConfigError);

    // The formula reads the amplification from the configuration.
    nlohmann::json amplified = with_inflight(157);
    amplified["limits"]["amplification"] = 2.0;
    EXPECT_NO_THROW((void)parse_config(amplified, "a.json", fake_env({})));
    amplified["limits"]["max_inflight_calls"] = 158;
    EXPECT_THROW((void)parse_config(amplified, "a.json", fake_env({})), ConfigError);

    nlohmann::json no_clients = one_upstream();
    no_clients["limits"] = {{"clients_per_upstream", 0}};
    EXPECT_THROW((void)parse_config(no_clients, "a.json", fake_env({})), ConfigError);

    // An HTTP upstream gets clients_per_upstream sessions; a launched one gets one process.
    nlohmann::json mixed = {
        {"upstreams", {{"web", {{"url", "http://127.0.0.1:1/mcp"}}}, {"files", {{"command", {"x"}}}}}}};
    const Config sessions = parse_config(mixed, "a.json", fake_env({}));
    for (const auto& upstream : sessions.upstreams) {
        EXPECT_EQ(upstream.clients, upstream.launched() ? 1U : 8U) << upstream.id;
    }
}

TEST(CircuitBreaker, FollowsFakeClock) {
    auto now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
    CircuitBreaker circuit(3, std::chrono::seconds(5), [&now] { return now; });
    EXPECT_TRUE(circuit.allows_calls());
    circuit.record_failure();
    circuit.record_failure();
    EXPECT_TRUE(circuit.allows_calls());
    circuit.record_success();
    circuit.record_failure();
    circuit.record_failure();
    EXPECT_TRUE(circuit.allows_calls()) << "a success starts the count again";
    circuit.record_failure();
    EXPECT_EQ(circuit.state(), CircuitBreaker::State::eOpen);
    EXPECT_FALSE(circuit.allows_calls());
    EXPECT_FALSE(circuit.take_probe());
    now += std::chrono::milliseconds(4999);
    EXPECT_FALSE(circuit.take_probe());
    now += std::chrono::milliseconds(1);
    EXPECT_TRUE(circuit.take_probe());
    EXPECT_EQ(circuit.state(), CircuitBreaker::State::eHalfOpen);
    EXPECT_FALSE(circuit.allows_calls());
    EXPECT_FALSE(circuit.take_probe()) << "one probe per pause";
    circuit.record_failure();
    EXPECT_EQ(circuit.state(), CircuitBreaker::State::eOpen);
    now += std::chrono::seconds(4);
    EXPECT_FALSE(circuit.take_probe());
    now += std::chrono::seconds(1);
    EXPECT_TRUE(circuit.take_probe());
    circuit.record_success();
    EXPECT_EQ(circuit.state(), CircuitBreaker::State::eClosed);
    EXPECT_TRUE(circuit.allows_calls());
}

TEST(LogRedaction, PlantedSecretNeverAppears) {
    auto redactor = std::make_shared<Redactor>();
    redactor->add("s3cr3t-planted-value");
    redactor->add("quote\"and\\slash");
    redactor->add("abc");  // too short to redact
    std::vector<std::string> lines;
    Logger logger(
        LogLevel::eDebug, [&lines](std::string_view line) { lines.emplace_back(line); }, redactor);
    logger.info("event", {{"text", "the s3cr3t-planted-value is here"}});
    logger.warn("event", {{"nested", {{"deep", {"x", "s3cr3t-planted-value"}}}}});
    logger.error("event", {{"escaped", "quote\"and\\slash"}});
    logger.debug("s3cr3t-planted-value");
    logger.log(LogLevel::eInfo, "abc", {{"short", "abc"}});
    ASSERT_EQ(lines.size(), 5U);
    for (const auto& line : lines) {
        EXPECT_EQ(line.find("s3cr3t-planted-value"), std::string::npos) << line;
        EXPECT_EQ(line.find("quote\\\"and\\\\slash"), std::string::npos) << line;
        EXPECT_TRUE(nlohmann::json::accept(line)) << line;
    }
    EXPECT_NE(lines[0].find("[redacted]"), std::string::npos);
    EXPECT_NE(lines[2].find("[redacted]"), std::string::npos);
    EXPECT_NE(lines[4].find("abc"), std::string::npos);

    Logger quiet(
        LogLevel::eWarn, [&lines](std::string_view line) { lines.emplace_back(line); }, redactor);
    quiet.info("skipped");
    EXPECT_EQ(lines.size(), 5U);
}

TEST(ConfigFile, UnsafeOwnershipIsRefused) {
    const std::string body = one_upstream().dump();
    const auto good = write_private_file("good.json", body, 0600);
    EXPECT_NO_THROW((void)load_config_file(good, fake_env({})));
    const auto group_writable = write_private_file("group.json", body, 0620);
    EXPECT_THROW((void)load_config_file(group_writable, fake_env({})), ConfigError);
    const auto world_writable = write_private_file("world.json", body, 0602);
    EXPECT_THROW((void)load_config_file(world_writable, fake_env({})), ConfigError);
    EXPECT_THROW((void)load_config_file(test_dir(), fake_env({})), ConfigError) << "a directory";
    EXPECT_THROW((void)load_config_file(test_dir() + "/missing.json", fake_env({})), ConfigError);

    // A secret file is held to the same rule.
    const auto open_secret = write_private_file("open-secret", "value", 0666);
    nlohmann::json document = one_upstream();
    document["upstreams"]["files"]["env"] = {{"TOKEN", "file:" + open_secret}};
    const auto with_open_secret = write_private_file("secret.json", document.dump(), 0600);
    EXPECT_THROW((void)load_config_file(with_open_secret, fake_env({})), ConfigError);

    const auto broken = write_private_file("broken.json", "{ not json", 0600);
    EXPECT_THROW((void)load_config_file(broken, fake_env({})), ConfigError);

    // A refused file launches nothing: the fixture would record its start.
    const auto starts = std::filesystem::path(test_dir()) / "starts";
    std::filesystem::remove(starts);
    nlohmann::json launching = {
        {"upstreams",
         {{"fixture", {{"command", {test::fixture_program(), "--starts-file", starts.string()}}}}}}};
    const auto unsafe = write_private_file("unsafe.json", launching.dump(), 0666);
    EXPECT_THROW((void)load_config_file(unsafe, fake_env({})), ConfigError);
    EXPECT_FALSE(std::filesystem::exists(starts));
}

TEST(BindPolicy, NonLoopbackNeedsAuthOrExplicitFlag) {
    nlohmann::json document = one_upstream();
    document["listen"] = {{"host", "0.0.0.0"}};
    try {
        (void)parse_config(document, "a.json", fake_env({}));
        FAIL() << "a wildcard bind was accepted";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "listen.host");
    }
    document["listen"]["insecure_bind"] = true;
    EXPECT_NO_THROW((void)parse_config(document, "a.json", fake_env({})));
    for (const char* host : {"127.0.0.1", "127.1.2.3", "localhost", "::1"}) {
        nlohmann::json loopback = one_upstream();
        loopback["listen"] = {{"host", host}};
        EXPECT_NO_THROW((void)parse_config(loopback, "a.json", fake_env({}))) << host;
    }
    nlohmann::json admin = one_upstream();
    admin["admin"] = {{"host", "0.0.0.0"}};
    EXPECT_THROW((void)parse_config(admin, "a.json", fake_env({})), ConfigError);
    admin["admin"]["insecure_bind"] = true;
    EXPECT_NO_THROW((void)parse_config(admin, "a.json", fake_env({})));

    // With the flag the gateway starts and says the bind is insecure.
    test::HttpFixture upstream;
    auto config = test::test_config({{"web", {{"url", upstream.url()}}}});
    config["listen"] = {{"host", "0.0.0.0"}, {"port", 0}, {"insecure_bind", true}};
    test::GatewayRunner runner(config);
    EXPECT_TRUE(runner.logged("\"insecure_bind\""));
    EXPECT_NE(runner.port(), 0);
}

TEST(BindPolicy, OnlyLoopbackAddressesAreLoopback) {
    for (const char* host : {"localhost", "127.0.0.1", "127.255.0.9", "::1", "[::1]"}) {
        EXPECT_TRUE(is_loopback_host(host)) << host;
    }
    for (const char* host : {"127.example.com", "127.0.0.1.example.com", "127.1", "10.0.0.1", "::2",
                             "[::1", "localhost.example.com", ""}) {
        EXPECT_FALSE(is_loopback_host(host)) << host;
    }
    nlohmann::json named = one_upstream();
    named["listen"] = {{"host", "127.example.com"}};
    try {
        (void)parse_config(named, "a.json", fake_env({}));
        FAIL() << "a host name was taken for a loopback address";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "listen.host");
    }
    nlohmann::json bearer = {
        {"upstreams",
         {{"web",
           {{"url", "http://127.example.com/mcp"}, {"bearer_token", "token-0123456789abcdef"}}}}}};
    try {
        (void)parse_config(bearer, "a.json", fake_env({}));
        FAIL() << "a bearer token over http:// to a host name was accepted";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "upstreams.web.bearer_token");
    }
}

TEST(SupervisorBackoff, DoublesUpToTheCapWithBoundedJitter) {
    using std::chrono::milliseconds;
    EXPECT_EQ(restart_backoff(0, milliseconds(1000), milliseconds(60000), 0.5), milliseconds(1000));
    EXPECT_EQ(restart_backoff(1, milliseconds(1000), milliseconds(60000), 0.5), milliseconds(2000));
    EXPECT_EQ(restart_backoff(2, milliseconds(1000), milliseconds(60000), 0.5), milliseconds(4000));
    EXPECT_EQ(restart_backoff(10, milliseconds(1000), milliseconds(60000), 0.5), milliseconds(60000));
    EXPECT_EQ(restart_backoff(1000, milliseconds(1000), milliseconds(60000), 0.5), milliseconds(60000));
    EXPECT_EQ(restart_backoff(0, milliseconds(1000), milliseconds(60000), 0.0), milliseconds(800));
    EXPECT_EQ(restart_backoff(0, milliseconds(1000), milliseconds(60000), 1.0), milliseconds(1200));
    EXPECT_EQ(restart_backoff(10, milliseconds(1000), milliseconds(60000), 1.0), milliseconds(60000));
}

TEST(TlsAndAuthConfig, KeysAreCheckedAndSecretsKept) {
    const auto refused_key = [](const nlohmann::json& document) -> std::string {
        try {
            (void)parse_config(document, "/etc/junction/junction.json",
                               fake_env({{"TOKEN", "env-token-0123456789"}}));
        } catch (const ConfigError& error) {
            return error.key();
        }
        return "accepted";
    };
    const auto remote = [](nlohmann::json entry) {
        return nlohmann::json{{"upstreams", {{"web", std::move(entry)}}}};
    };
    // HTTPS upstreams take TLS settings, relative paths from the file's directory, and a token.
    auto document = remote({{"url", "https://mcp.example.com/mcp"},
                            {"bearer_token", "${TOKEN}"},
                            {"tls",
                             {{"ca_files", {"ca.pem"}},
                              {"system_roots", false},
                              {"certificate_file", "/abs/client.pem"},
                              {"key_file", "client-key.pem"},
                              {"server_name", "mcp.internal"}}}});
    auto config = parse_config(document, "/etc/junction/junction.json",
                               fake_env({{"TOKEN", "env-token-0123456789"}}));
    ASSERT_TRUE(config.upstreams[0].tls.has_value());
    const auto& tls = *config.upstreams[0].tls;
    EXPECT_EQ(tls.ca_files, (std::vector<std::filesystem::path>{"/etc/junction/ca.pem"}));
    EXPECT_EQ(tls.certificate_file, std::filesystem::path("/abs/client.pem"));
    EXPECT_EQ(tls.key_file, std::filesystem::path("/etc/junction/client-key.pem"));
    EXPECT_FALSE(tls.system_roots);
    EXPECT_EQ(tls.server_name, "mcp.internal");
    EXPECT_EQ(config.upstreams[0].bearer_token, "env-token-0123456789");
    EXPECT_NE(std::find(config.secrets.begin(), config.secrets.end(), "env-token-0123456789"),
              config.secrets.end());
    // A literal token is a secret too.
    config = parse_config(
        remote({{"url", "https://mcp.example.com/mcp"}, {"bearer_token", "literal-token"}}), "a.json",
        fake_env({}));
    EXPECT_NE(std::find(config.secrets.begin(), config.secrets.end(), "literal-token"),
              config.secrets.end());

    EXPECT_EQ(refused_key(remote({{"url", "http://mcp.example.com/mcp"}, {"bearer_token", "t"}})),
              "upstreams.web.bearer_token");
    EXPECT_EQ(refused_key(remote({{"url", "http://127.0.0.1:9/mcp"}, {"bearer_token", "t"}})),
              "accepted");
    EXPECT_EQ(refused_key(remote({{"url", "http://[::1]:9/mcp"}, {"bearer_token", "t"}})), "accepted");
    EXPECT_EQ(refused_key(remote({{"url", "https://x/mcp"}, {"bearer_token", ""}})),
              "upstreams.web.bearer_token");
    EXPECT_EQ(
        refused_key(remote({{"url", "http://127.0.0.1:9/mcp"}, {"tls", nlohmann::json::object()}})),
        "upstreams.web.tls");
    EXPECT_EQ(refused_key(remote({{"command", {"server"}}, {"bearer_token", "t"}})),
              "upstreams.web.bearer_token");
    EXPECT_EQ(refused_key(remote({{"url", "https://x/mcp"}, {"tls", {{"system_roots", false}}}})),
              "upstreams.web.tls.ca_files");
    EXPECT_EQ(refused_key(remote({{"url", "https://x/mcp"}, {"tls", {{"key_file", "k.pem"}}}})),
              "upstreams.web.tls.certificate_file");
    EXPECT_EQ(refused_key(remote({{"url", "https://x/mcp"}, {"tls", {{"verify", false}}}})),
              "upstreams.web.tls.verify");

    // The client endpoint's TLS and tokens.
    document = one_upstream();
    document["listen"] = {{"tls",
                           {{"certificate_file", "cert.pem"},
                            {"key_file", "key.pem"},
                            {"client_ca_files", {"clients.pem"}},
                            {"min_version", "1.3"}}}};
    document["auth"] = {{"tokens", {{{"principal", "alice"}, {"token", "${TOKEN}"}}}}};
    config = parse_config(document, "/etc/junction/junction.json",
                          fake_env({{"TOKEN", "env-token-0123456789"}}));
    ASSERT_TRUE(config.listen_tls.has_value());
    EXPECT_EQ(config.listen_tls->certificate_file, std::filesystem::path("/etc/junction/cert.pem"));
    EXPECT_EQ(config.listen_tls->client_ca_files,
              (std::vector<std::filesystem::path>{"/etc/junction/clients.pem"}));
    EXPECT_TRUE(config.listen_tls->tls13_only);
    EXPECT_EQ(config.listen_tls->check_interval, std::chrono::seconds(60));
    ASSERT_EQ(config.client_tokens.size(), 1U);
    EXPECT_EQ(config.client_tokens[0].principal, "alice");
    EXPECT_NE(std::find(config.secrets.begin(), config.secrets.end(), "env-token-0123456789"),
              config.secrets.end());

    const auto with_auth = [](nlohmann::json tokens) {
        nlohmann::json value = one_upstream();
        value["auth"] = {{"tokens", std::move(tokens)}};
        return value;
    };
    EXPECT_EQ(refused_key(with_auth({{{"principal", "alice"}, {"token", "short"}}})),
              "auth.tokens[0].token");
    EXPECT_EQ(refused_key(with_auth({{{"principal", "a"}, {"token", "same-token-0123456789"}},
                                     {{"principal", "b"}, {"token", "same-token-0123456789"}}})),
              "auth.tokens[1].token");
    EXPECT_EQ(refused_key(with_auth({{{"principal", "has space"}, {"token", "token-0123456789ab"}}})),
              "auth.tokens[0].principal");
    EXPECT_EQ(refused_key(with_auth(nlohmann::json::array())), "auth.tokens");
    nlohmann::json no_key = one_upstream();
    no_key["listen"] = {{"tls", {{"certificate_file", "cert.pem"}}}};
    EXPECT_EQ(refused_key(no_key), "listen.tls.key_file");
    no_key["listen"]["tls"]["key_file"] = "key.pem";
    no_key["listen"]["tls"]["min_version"] = "1.1";
    EXPECT_EQ(refused_key(no_key), "listen.tls.min_version");
    no_key["listen"]["tls"]["min_version"] = "1.3";
    no_key["listen"]["tls"]["check_interval_ms"] = -1;
    EXPECT_EQ(refused_key(no_key), "listen.tls.check_interval_ms");
}

TEST(BindPolicy, NonLoopbackIsAllowedWithTlsAndTokensTogether) {
    const nlohmann::json tls = {{"certificate_file", "cert.pem"}, {"key_file", "key.pem"}};
    const nlohmann::json auth = {
        {"tokens", {{{"principal", "alice"}, {"token", "token-0123456789ab"}}}}};
    nlohmann::json document = one_upstream();
    document["listen"] = {{"host", "0.0.0.0"}, {"tls", tls}};
    EXPECT_THROW((void)parse_config(document, "a.json", fake_env({})), ConfigError);
    document["auth"] = auth;
    EXPECT_NO_THROW((void)parse_config(document, "a.json", fake_env({})));
    document["listen"].erase("tls");
    EXPECT_THROW((void)parse_config(document, "a.json", fake_env({})), ConfigError);
}

TEST(TlsFiles, UnusableFilesFailTheCheckNamingTheKey) {
    nlohmann::json document = one_upstream();
    document["listen"] = {
        {"tls", {{"certificate_file", "/nonexistent/cert.pem"}, {"key_file", "/nonexistent/key.pem"}}}};
    const auto config = parse_config(document, "a.json", fake_env({}));
    try {
        check_tls(config);
        FAIL() << "a missing certificate passed the check";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "listen.tls");
    }
    nlohmann::json upstream = {
        {"upstreams",
         {{"web", {{"url", "https://x/mcp"}, {"tls", {{"ca_files", {"/nonexistent/ca.pem"}}}}}}}}};
    try {
        check_tls(parse_config(upstream, "a.json", fake_env({})));
        FAIL() << "a missing authority passed the check";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.key(), "upstreams.web.tls");
    }
}

TEST(LogRedaction, SecretsAddedLaterAreCleanedAndEarlierReferencesStayValid) {
    auto redactor = std::make_shared<Redactor>();
    redactor->add("first-secret-value");
    redactor->add("first-secret-value");
    EXPECT_EQ(redactor->size(), 1U);
    std::vector<std::string> lines;
    Logger logger(
        LogLevel::eInfo, [&lines](std::string_view line) { lines.emplace_back(line); }, redactor);
    const Redactor& before = logger.redactor();
    logger.add_secrets({"first-secret-value"});
    EXPECT_EQ(&logger.redactor(), &before) << "a known secret made a new redactor";
    logger.add_secrets({"second-secret-value"});
    EXPECT_NE(&logger.redactor(), &before);
    EXPECT_EQ(before.apply("second-secret-value"), "second-secret-value");
    logger.info("event", {{"a", "first-secret-value"}, {"b", "second-secret-value"}});
    logger.debug("hidden");
    logger.set_level(LogLevel::eDebug);
    logger.debug("shown");
    ASSERT_EQ(lines.size(), 2U);
    EXPECT_EQ(lines[0].find("secret-value"), std::string::npos) << lines[0];
    EXPECT_NE(lines[1].find("shown"), std::string::npos);
}

TEST(InFlightLimit, ANewCeilingAppliesToTheNextCall) {
    InFlightLimit limit(2);
    ASSERT_TRUE(limit.try_acquire());
    ASSERT_TRUE(limit.try_acquire());
    limit.set_limit(1);
    EXPECT_FALSE(limit.try_acquire());
    limit.release();
    EXPECT_FALSE(limit.try_acquire()) << "one call is still in flight";
    limit.release();
    EXPECT_TRUE(limit.try_acquire());
    limit.set_limit(3);
    EXPECT_TRUE(limit.try_acquire());
    EXPECT_TRUE(limit.try_acquire());
    EXPECT_FALSE(limit.try_acquire());
    EXPECT_EQ(limit.in_flight(), 3U);
    EXPECT_EQ(limit.limit(), 3U);
}

TEST(ConfigReload, ComparesKeyByKey) {
    const nlohmann::json base = {
        {"auth", {{"tokens", {{{"principal", "ops"}, {"token", "token-a-0123456789abcdef"}}}}}},
        {"upstreams",
         {{"files", {{"command", {"server-files"}}}}, {"web", {{"url", "http://127.0.0.1:9/mcp"}}}}}};
    const Config running = parse_config(base, "a.json", fake_env({}));
    const auto same = compare_configs(running, running);
    EXPECT_TRUE(same.live.empty());
    EXPECT_TRUE(same.restart.empty());

    auto changed = base;
    changed["log_level"] = "warn";
    changed["auth"]["tokens"][0]["token"] = "token-b-0123456789abcdef";
    changed["limits"] = {
        {"max_inflight_calls", 50}, {"max_inflight_per_upstream", 8}, {"call_timeout_ms", 500}};
    changed["upstreams"]["web"]["max_inflight"] = 2;
    const auto live = compare_configs(running, parse_config(changed, "a.json", fake_env({})));
    EXPECT_TRUE(live.restart.empty());
    EXPECT_EQ(live.live,
              (std::vector<std::string>{"auth.tokens", "log_level", "limits.max_inflight_calls",
                                        "limits.max_inflight_per_upstream", "limits.call_timeout_ms",
                                        "upstreams.files.max_inflight", "upstreams.web.max_inflight"}));

    using Keys = std::vector<std::string>;
    const auto restart_of = [&](const std::function<void(nlohmann::json&)>& edit) {
        auto document = base;
        edit(document);
        return compare_configs(running, parse_config(document, "a.json", fake_env({}))).restart;
    };
    EXPECT_EQ(restart_of([](nlohmann::json& d) { d["listen"] = {{"port", 8081}}; }),
              Keys{"listen.port"});
    EXPECT_EQ(restart_of([](nlohmann::json& d) { d.erase("auth"); }), Keys{"auth.tokens"});
    EXPECT_EQ(restart_of([](nlohmann::json& d) { d["io_threads"] = 4; }), Keys{"io_threads"});
    EXPECT_EQ(restart_of([](nlohmann::json& d) { d["limits"] = {{"max_result_bytes", 1048576}}; }),
              Keys{"limits.max_result_bytes"});
    // A launched server keeps its one session; the HTTP server's sessions follow the default.
    EXPECT_EQ(restart_of([](nlohmann::json& d) { d["limits"] = {{"clients_per_upstream", 3}}; }),
              (Keys{"limits.clients_per_upstream", "upstreams.web"}));
    EXPECT_EQ(restart_of([](nlohmann::json& d) { d["upstreams"]["files"]["command"] = {"other"}; }),
              Keys{"upstreams.files"});
    EXPECT_EQ(restart_of([](nlohmann::json& d) { d["upstreams"].erase("web"); }),
              Keys{"upstreams.web"});
    EXPECT_EQ(
        restart_of([](nlohmann::json& d) { d["upstreams"]["more"] = {{"command", {"server-more"}}}; }),
        Keys{"upstreams.more"});
}

TEST(ConfigReload, ListenTlsChangesApplyWhileTlsStaysOn) {
    nlohmann::json base = one_upstream();
    base["listen"] = {{"tls", {{"certificate_file", "cert.pem"}, {"key_file", "key.pem"}}}};
    const Config running = parse_config(base, "a.json", fake_env({}));
    const auto changes_of = [&](const std::function<void(nlohmann::json&)>& edit) {
        auto document = base;
        edit(document);
        return compare_configs(running, parse_config(document, "a.json", fake_env({})));
    };
    using Keys = std::vector<std::string>;

    const auto renewed = changes_of([](nlohmann::json& d) {
        d["listen"]["tls"]["certificate_file"] = "renewed.pem";
        d["listen"]["tls"]["client_ca_files"] = {"clients.pem"};
        d["listen"]["tls"]["min_version"] = "1.3";
    });
    EXPECT_EQ(renewed.live, Keys{"listen.tls"});
    EXPECT_TRUE(renewed.restart.empty());

    const auto interval =
        changes_of([](nlohmann::json& d) { d["listen"]["tls"]["check_interval_ms"] = 1000; });
    EXPECT_TRUE(interval.live.empty());
    EXPECT_EQ(interval.restart, Keys{"listen.tls.check_interval_ms"});

    // TLS turns on or off only at start.
    EXPECT_EQ(changes_of([](nlohmann::json& d) { d["listen"].erase("tls"); }).restart,
              Keys{"listen.tls"});
    const Config plain = parse_config(one_upstream(), "a.json", fake_env({}));
    EXPECT_EQ(compare_configs(plain, running).restart, Keys{"listen.tls"});
}

TEST(ClientOAuthConfig, DefaultsAndRefusals) {
    const auto with_oauth = [](const std::function<void(nlohmann::json&)>& edit) {
        nlohmann::json document = one_upstream();
        nlohmann::json oauth = {{"resource", "https://mcp.example.com/mcp"},
                                {"issuer", "https://auth.example.com/tenant"}};
        edit(oauth);
        document["auth"] = {{"oauth", std::move(oauth)}};
        return document;
    };
    const auto refused_key = [](const nlohmann::json& document) -> std::string {
        try {
            (void)parse_config(document, "a.json", fake_env({}));
        } catch (const ConfigError& error) {
            return error.key();
        }
        return "accepted";
    };

    const auto config = parse_config(with_oauth([](nlohmann::json&) {}), "a.json", fake_env({}));
    ASSERT_TRUE(config.client_oauth);
    const auto& oauth = *config.client_oauth;
    EXPECT_EQ(oauth.audiences, std::vector<std::string>{"https://mcp.example.com/mcp"});
    EXPECT_EQ(oauth.algorithms.size(), g_OAUTH_ALGORITHMS.size());
    EXPECT_EQ(oauth.token_types, std::vector<std::string>{"at+jwt"});
    EXPECT_EQ(oauth.principal_claim, "sub");
    EXPECT_EQ(oauth.leeway, std::chrono::seconds(60));
    EXPECT_TRUE(config.client_tokens.empty());
    EXPECT_TRUE(config.authenticates());

    const auto types = parse_config(
        with_oauth([](nlohmann::json& o) { o["token_types"] = {"application/AT+JWT", "JWT"}; }),
        "a.json", fake_env({}));
    EXPECT_EQ(types.client_oauth->token_types, (std::vector<std::string>{"at+jwt", "jwt"}));

    using Edit = std::function<void(nlohmann::json&)>;
    const std::vector<std::pair<std::string, Edit>> refusals = {
        {"auth.oauth.resource",
         [](nlohmann::json& o) { o["resource"] = "http://mcp.example.com/mcp"; }},
        {"auth.oauth.issuer", [](nlohmann::json& o) { o["issuer"] = "https://auth.example.com/?x=1"; }},
        {"auth.oauth.issuer", [](nlohmann::json& o) { o.erase("issuer"); }},
        {"auth.oauth.audiences", [](nlohmann::json& o) { o["audiences"] = nlohmann::json::array(); }},
        {"auth.oauth.jwks_uri", [](nlohmann::json& o) { o["jwks_uri"] = "ftp://auth.example.com/k"; }},
        {"auth.oauth.algorithms", [](nlohmann::json& o) { o["algorithms"] = {"RS256", "HS256"}; }},
        {"auth.oauth.algorithms", [](nlohmann::json& o) { o["algorithms"] = {"none"}; }},
        {"auth.oauth.token_types", [](nlohmann::json& o) { o["token_types"] = {"id+jwt"}; }},
        {"auth.oauth.required_scopes", [](nlohmann::json& o) { o["required_scopes"] = {"a b"}; }},
        {"auth.oauth.scopes_supported", [](nlohmann::json& o) { o["scopes_supported"] = {""}; }},
        {"auth.oauth.principal_claim", [](nlohmann::json& o) { o["principal_claim"] = ""; }},
        {"auth.oauth.leeway_seconds", [](nlohmann::json& o) { o["leeway_seconds"] = 301; }},
        {"auth.oauth.tls.server_name",
         [](nlohmann::json& o) { o["tls"] = {{"server_name", "auth.internal"}}; }},
        {"auth.oauth.client_id", [](nlohmann::json& o) { o["client_id"] = "x"; }},
    };
    for (const auto& [key, edit] : refusals) {
        EXPECT_EQ(refused_key(with_oauth(edit)), key);
    }
    nlohmann::json empty = one_upstream();
    empty["auth"] = nlohmann::json::object();
    EXPECT_EQ(refused_key(empty), "auth");
    nlohmann::json reserved = one_upstream();
    reserved["auth"] = {{"tokens", {{{"principal", "oauth:ops"}, {"token", "token-0123456789ab"}}}}};
    EXPECT_EQ(refused_key(reserved), "auth.tokens[0].principal");

    // TLS with OAuth alone allows a non-loopback address.
    auto remote = with_oauth([](nlohmann::json&) {});
    remote["listen"] = {{"host", "0.0.0.0"},
                        {"tls", {{"certificate_file", "cert.pem"}, {"key_file", "key.pem"}}}};
    EXPECT_EQ(refused_key(remote), "accepted");

    // OAuth settings take a restart; tokens beside them change while serving.
    const auto running = parse_config(with_oauth([](nlohmann::json&) {}), "a.json", fake_env({}));
    auto tokens = with_oauth([](nlohmann::json&) {});
    tokens["auth"]["tokens"] = {{{"principal", "ops"}, {"token", "token-0123456789ab"}}};
    const auto added = compare_configs(running, parse_config(tokens, "a.json", fake_env({})));
    EXPECT_EQ(added.live, std::vector<std::string>{"auth.tokens"});
    EXPECT_TRUE(added.restart.empty());
    const auto changed = compare_configs(
        running, parse_config(with_oauth([](nlohmann::json& o) { o["leeway_seconds"] = 5; }), "a.json",
                              fake_env({})));
    EXPECT_EQ(changed.restart, std::vector<std::string>{"auth.oauth"});
}

TEST(OAuthConfig, KeysAreCheckedAndSecretsKept) {
    const auto env = fake_env({{"SECRET", "oauth-secret-value-0123"}});
    const auto remote = [](nlohmann::json oauth, const std::string& url) {
        return nlohmann::json{{"upstreams", {{"web", {{"url", url}, {"oauth", std::move(oauth)}}}}}};
    };
    const auto refused_key = [&env](const nlohmann::json& document) -> std::string {
        try {
            (void)parse_config(document, "/etc/junction/junction.json", env);
        } catch (const ConfigError& error) {
            return error.key();
        }
        return "accepted";
    };
    const nlohmann::json good = {{"client_id", "gateway"},
                                 {"client_secret", "${SECRET}"},
                                 {"authorization_servers", {"https://auth.example.com"}}};
    const Config config = parse_config(remote(good, "https://mcp.example.com/mcp"), "a.json", env);
    ASSERT_TRUE(config.upstreams[0].oauth);
    EXPECT_EQ(config.upstreams[0].oauth->client_secret, "oauth-secret-value-0123");
    EXPECT_NE(std::find(config.secrets.begin(), config.secrets.end(), "oauth-secret-value-0123"),
              config.secrets.end());

    const auto refused = [&](const std::function<void(nlohmann::json&)>& edit,
                             const std::string& url = "https://mcp.example.com/mcp") {
        auto oauth = good;
        edit(oauth);
        return refused_key(remote(oauth, url));
    };
    EXPECT_EQ(refused([](nlohmann::json&) {}, "http://127.0.0.1:9/mcp"), "accepted");
    EXPECT_EQ(refused([](nlohmann::json&) {}, "http://mcp.example.com/mcp"), "upstreams.web.oauth");
    EXPECT_EQ(refused([](nlohmann::json& o) { o.erase("client_id"); }),
              "upstreams.web.oauth.client_id");
    EXPECT_EQ(refused([](nlohmann::json& o) { o.erase("client_secret"); }), "upstreams.web.oauth");
    EXPECT_EQ(refused([](nlohmann::json& o) { o["private_key"] = "not a key"; }),
              "upstreams.web.oauth");
    EXPECT_EQ(refused([](nlohmann::json& o) {
                  o.erase("client_secret");
                  o["private_key"] = "not a key";
              }),
              "upstreams.web.oauth.private_key");
    EXPECT_EQ(refused([](nlohmann::json& o) { o["method"] = "private_key_jwt"; }),
              "upstreams.web.oauth.method");
    EXPECT_EQ(refused([](nlohmann::json& o) { o["method"] = "magic"; }), "upstreams.web.oauth.method");
    EXPECT_EQ(refused([](nlohmann::json& o) { o["key_id"] = "k1"; }), "upstreams.web.oauth.key_id");
    EXPECT_EQ(refused([](nlohmann::json& o) {
                  o["authorization_servers"] = {"https://auth.example.com/tenant"};
              }),
              "upstreams.web.oauth.authorization_servers");
    EXPECT_EQ(refused([](nlohmann::json& o) { o["audience"] = "x"; }), "upstreams.web.oauth.audience");

    auto with_token = remote(good, "https://mcp.example.com/mcp");
    with_token["upstreams"]["web"]["bearer_token"] = "a-bearer-token-0123456789";
    EXPECT_EQ(refused_key(with_token), "upstreams.web.oauth");
    EXPECT_EQ(refused_key({{"upstreams", {{"local", {{"command", {"server"}}, {"oauth", good}}}}}}),
              "upstreams.local.oauth");
}

}  // namespace
}  // namespace junction
