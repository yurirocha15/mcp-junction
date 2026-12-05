#pragma once

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace junction {

inline constexpr std::size_t g_KIB = 1024;
inline constexpr std::size_t g_MIB = 1024 * g_KIB;

/// What a message from an upstream may hold beyond its result: the JSON-RPC envelope.
inline constexpr std::size_t g_ENVELOPE_ALLOWANCE_BYTES = 64 * g_KIB;

/// A configuration the gateway refuses, naming the file and the key.
class ConfigError : public std::runtime_error {
   public:
    ConfigError(const std::string& source, const std::string& key, const std::string& message);
    [[nodiscard]] const std::string& key() const { return key_; }

   private:
    std::string key_;
};

/// Which protocol the gateway speaks to an upstream.
enum class UpstreamProtocol {
    eAuto,    ///< Ask with server/discover and fall back to initialize.
    eModern,  ///< Protocol revision 2026-07-28 only.
    eLegacy,  ///< initialize and a session, as revisions up to 2025-11-25 use.
};

/// How the gateway checks an HTTPS upstream's certificate, and the certificate it shows.
struct UpstreamTls {
    /// Trust the operating system's certificate authorities as well as `ca_files`.
    bool system_roots = true;
    std::vector<std::filesystem::path> ca_files;
    /// The gateway's own certificate and key, for a server that asks for one.
    std::filesystem::path certificate_file;
    std::filesystem::path key_file;
    /// The name the server's certificate must hold, when it is not the URL's host.
    std::string server_name;

    bool operator==(const UpstreamTls&) const = default;
};

/// How the gateway obtains OAuth tokens for an HTTP server that asks for them: the client
/// credentials grant, with a client secret or a private key that signs assertions.
struct UpstreamOAuth {
    std::string client_id;
    /// Set when the gateway authenticates with a client secret.
    std::string client_secret;
    /// A PEM private key, set when the gateway authenticates with `private_key_jwt`.
    std::string private_key;
    /// The `kid` of the assertions the private key signs.
    std::string key_id;
    /// `client_secret_basic`, `client_secret_post` or `private_key_jwt`; empty chooses one from
    /// the credentials and what the authorization server lists.
    std::string method;
    /// The scope to request; empty takes the server's challenge or its listed scopes.
    std::string scope;
    /// The origins, besides the server's own, that metadata and tokens may come from.
    std::vector<std::string> authorization_servers;

    bool operator==(const UpstreamOAuth&) const = default;
};

/// One upstream MCP server.
struct UpstreamConfig {
    std::string id;
    /// The program and its arguments, for a server the gateway launches; empty for HTTP.
    std::vector<std::string> command;
    /// The launched server's own variables, with secrets resolved.
    std::map<std::string, std::string> env;
    std::optional<std::filesystem::path> cwd;
    /// Pass the launched server's standard error to the gateway's log instead of discarding it.
    bool log_stderr = false;
    /// The server's Streamable HTTP endpoint, for a server the gateway does not launch.
    std::string url;
    /// Sent as `Authorization: Bearer` on every request to an HTTP server; empty sends none.
    std::string bearer_token;
    /// Certificate settings of an `https://` server; unset trusts the system's authorities.
    std::optional<UpstreamTls> tls;
    /// OAuth for an HTTP server that asks for a token; unset sends none.
    std::optional<UpstreamOAuth> oauth;
    UpstreamProtocol protocol = UpstreamProtocol::eAuto;
    /// The gateway is not ready while a required upstream is unavailable.
    bool required = true;
    /// How many times a launched server is started again after it ends unexpectedly.
    std::size_t max_restarts = 3;
    /// Sessions the gateway keeps with this upstream; calls are spread over them in turn.
    std::size_t clients = 1;
    /// Calls forwarded to this upstream at once at most.
    std::size_t max_inflight = 64;

    [[nodiscard]] bool launched() const { return !command.empty(); }

    bool operator==(const UpstreamConfig&) const = default;
};

/// The certificate the client endpoint serves with, and the authorities of client certificates.
struct ListenTls {
    std::filesystem::path certificate_file;
    std::filesystem::path key_file;
    /// When set, a client must show a certificate that chains to one of these.
    std::vector<std::filesystem::path> client_ca_files;
    /// Accept TLS 1.3 only, instead of 1.2 and 1.3.
    bool tls13_only = false;
    /// How often the gateway checks the files for a change; zero leaves reloading them to SIGHUP.
    std::chrono::milliseconds check_interval{60000};

    bool operator==(const ListenTls&) const = default;
};

/// A bearer token a client may send, and who it stands for.
struct ClientToken {
    std::string principal;
    std::string token;

    bool operator==(const ClientToken&) const = default;
};

/// The JOSE signature algorithms the gateway verifies OAuth access tokens with.
inline constexpr std::array<std::string_view, 10> g_OAUTH_ALGORITHMS = {
    "RS256", "RS384", "RS512", "PS256", "PS384", "PS512", "ES256", "ES384", "ES512", "EdDSA"};

/// The principals of OAuth access tokens start with this, so none matches a configured token's.
inline constexpr std::string_view g_OAUTH_PRINCIPAL_PREFIX = "oauth:";

/// How the gateway accepts OAuth access tokens from clients: JWTs (RFC 9068) that a key of the
/// issuer's JWKS signs, issued for one of the gateway's audiences.
struct ClientOAuth {
    /// The gateway's canonical URL, published in its protected resource metadata.
    std::string resource;
    std::string issuer;
    /// The `aud` values a token may carry; one of them must be there.
    std::vector<std::string> audiences;
    /// Where the issuer's keys are; empty finds them in the issuer's metadata.
    std::string jwks_uri;
    /// The signature algorithms accepted, by their JOSE names.
    std::vector<std::string> algorithms;
    /// The `typ` header values accepted, compared without case and an `application/` prefix.
    std::vector<std::string> token_types;
    std::vector<std::string> scopes_supported;
    /// Scopes every request needs; a token without one is answered 403.
    std::vector<std::string> required_scopes;
    /// The claim that names the principal.
    std::string principal_claim = "sub";
    std::chrono::seconds leeway{60};
    /// How the issuer's metadata and keys are fetched over HTTPS.
    std::optional<UpstreamTls> tls;

    bool operator==(const ClientOAuth&) const = default;
};

/// A JWT `typ` value without case and without the `application/` prefix RFC 7515 lets it drop,
/// so `application/at+JWT` reads as `at+jwt`.
std::string oauth_token_type(std::string type);

/// The whole gateway configuration, after defaults and checks.
struct Config {
    std::string source;  ///< The file it was read from, for messages.

    std::string listen_host = "127.0.0.1";
    std::uint16_t listen_port = 8080;
    bool insecure_bind = false;
    std::vector<std::string> allowed_origins;
    std::vector<std::string> allowed_hosts;
    std::optional<ListenTls> listen_tls;
    /// The tokens clients authenticate with.
    std::vector<ClientToken> client_tokens;
    /// OAuth access tokens clients may authenticate with as well.
    std::optional<ClientOAuth> client_oauth;

    bool admin_enabled = true;
    std::string admin_host = "127.0.0.1";
    std::uint16_t admin_port = 9090;
    bool admin_insecure_bind = false;

    std::size_t io_threads = 2;
    std::string log_level = "info";

    std::size_t clients_per_upstream = 8;
    std::size_t max_inflight_calls = 100;
    std::size_t max_inflight_per_upstream = 64;
    std::size_t max_result_bytes = 4 * g_MIB;
    double amplification = 3.0;
    std::size_t memory_budget_bytes = 1280 * g_MIB;
    std::size_t max_catalog_items = 5000;
    std::size_t max_catalog_bytes = 8 * g_MIB;
    std::size_t max_entry_bytes = 64 * g_KIB;
    std::size_t max_description_chars = 2048;
    std::size_t max_stdio_children = 64;
    /// Entries per page of the lists the gateway serves; 0 serves each list as one page.
    std::size_t page_size = 100;
    std::chrono::milliseconds call_timeout{30000};
    std::chrono::milliseconds drain_timeout{10000};
    std::chrono::milliseconds upstream_close_timeout{5000};
    std::chrono::milliseconds shutdown_timeout{20000};
    std::chrono::milliseconds restart_backoff_initial{1000};
    std::chrono::milliseconds restart_backoff_max{60000};
    std::size_t circuit_failure_threshold = 5;
    std::chrono::milliseconds circuit_open_time{5000};

    std::vector<UpstreamConfig> upstreams;

    /// The client tokens, the upstreams' bearer tokens and OAuth credentials, and every value
    /// resolved from `${NAME}` or `file:`, so output can be cleaned of them.
    std::vector<std::string> secrets;

    /// Clients authenticate, with a configured token or an OAuth access token; without either the
    /// gateway serves them without authentication.
    [[nodiscard]] bool authenticates() const { return !client_tokens.empty() || client_oauth; }

    /// Clients connect over TLS and authenticate.
    [[nodiscard]] bool secured() const { return listen_tls.has_value() && authenticates(); }

    /// The most bytes one message from an upstream may hold.
    [[nodiscard]] std::size_t response_cap_bytes() const {
        return max_result_bytes + g_ENVELOPE_ALLOWANCE_BYTES;
    }
};

/// Reads a variable of the gateway's environment; nothing when it is unset.
using EnvLookup = std::function<std::optional<std::string>(const std::string&)>;

/// Reads the environment of this process.
std::optional<std::string> process_env(const std::string& name);

/// Checks that @p path may hold configuration: a regular file owned by this user or by root,
/// that neither its group nor others may write. Throws ConfigError otherwise.
void check_file_is_private(const std::filesystem::path& path, const std::string& key);

/// Builds the configuration from @p document, read from @p source. Throws ConfigError naming
/// the key for an unknown key, a value of the wrong type or range, a missing secret, or limits
/// that break the memory budget.
Config parse_config(const nlohmann::json& document, const std::string& source,
                    const EnvLookup& env = process_env);

/// Reads, checks and parses the file at @p path (check_file_is_private(), then parse_config()).
Config load_config_file(const std::filesystem::path& path, const EnvLookup& env = process_env);

/// The memory the in-flight calls may take at most: calls x amplification x message cap.
double memory_bound_bytes(std::size_t inflight_calls, double amplification, std::size_t message_cap);

/// Throws ConfigError when `max_inflight_calls` calls, each holding a message of
/// @p message_cap bytes amplified by `amplification`, would not fit `memory_budget_bytes`.
void check_memory_budget(const Config& config, std::size_t message_cap);

/// Whether @p host names a loopback address: `localhost`, an IPv4 address in 127.0.0.0/8, or
/// `::1` with or without brackets. A host name other than `localhost` is not one.
bool is_loopback_host(const std::string& host);

}  // namespace junction
