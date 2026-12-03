#include "config.hpp"

#include "naming.hpp"

#include <mcp/auth/client_authentication.hpp>

#include <boost/asio/ip/address.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>

namespace junction {

ConfigError::ConfigError(const std::string& source, const std::string& key, const std::string& message)
    : std::runtime_error(source + ": " + (key.empty() ? std::string() : key + ": ") + message),
      key_(key) {}

std::optional<std::string> process_env(const std::string& name) {
    const char* value = std::getenv(name.c_str());  // NOLINT(concurrency-mt-unsafe): read at start
    if (value == nullptr) {
        return std::nullopt;
    }
    return std::string(value);
}

void check_file_is_private(const std::filesystem::path& path, const std::string& key) {
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0) {
        throw ConfigError(path.string(), key,
                          std::string("cannot read the file: ") + std::strerror(errno));
    }
    if (!S_ISREG(info.st_mode)) {
        throw ConfigError(path.string(), key, "not a regular file");
    }
    if (info.st_uid != ::geteuid() && info.st_uid != 0) {
        throw ConfigError(path.string(), key,
                          "owned by another user; it must belong to this user or root");
    }
    if ((info.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        throw ConfigError(path.string(), key,
                          "its group or other users may write it; remove that permission");
    }
}

namespace {

/// Reads one JSON object of the configuration, naming keys by their dotted path.
class Section {
   public:
    Section(const std::string& source, const nlohmann::json& object, std::string path,
            std::initializer_list<std::string_view> allowed)
        : source_(source), object_(object), path_(std::move(path)) {
        if (!object_.is_object()) {
            throw ConfigError(source_, path_, "must be an object");
        }
        for (const auto& item : object_.items()) {
            if (std::find(allowed.begin(), allowed.end(), item.key()) == allowed.end()) {
                throw ConfigError(source_, key(item.key()), "unknown key");
            }
        }
    }

    [[nodiscard]] std::string key(std::string_view name) const {
        return path_.empty() ? std::string(name) : path_ + "." + std::string(name);
    }

    [[nodiscard]] const nlohmann::json* find(std::string_view name) const {
        const auto it = object_.find(std::string(name));
        return it == object_.end() ? nullptr : &*it;
    }

    void read(std::string_view name, std::string& out) const {
        if (const auto* value = find(name)) {
            if (!value->is_string()) {
                throw ConfigError(source_, key(name), "must be a string");
            }
            out = value->get<std::string>();
        }
    }

    void read(std::string_view name, bool& out) const {
        if (const auto* value = find(name)) {
            if (!value->is_boolean()) {
                throw ConfigError(source_, key(name), "must be true or false");
            }
            out = value->get<bool>();
        }
    }

    template <typename Integer>
    void read(std::string_view name, Integer& out, std::uint64_t min, std::uint64_t max) const {
        if (const auto* value = find(name)) {
            if (!value->is_number_unsigned() &&
                !(value->is_number_integer() && value->get<std::int64_t>() >= 0)) {
                throw ConfigError(source_, key(name), "must be a whole number of at least 0");
            }
            const auto number = value->get<std::uint64_t>();
            if (number < min || number > max) {
                throw ConfigError(
                    source_, key(name),
                    "must be between " + std::to_string(min) + " and " + std::to_string(max));
            }
            out = static_cast<Integer>(number);
        }
    }

    void read(std::string_view name, double& out, double min, double max) const {
        if (const auto* value = find(name)) {
            if (!value->is_number()) {
                throw ConfigError(source_, key(name), "must be a number");
            }
            const auto number = value->get<double>();
            if (!(number >= min && number <= max)) {
                std::ostringstream text;
                text << "must be between " << min << " and " << max;
                throw ConfigError(source_, key(name), text.str());
            }
            out = number;
        }
    }

    void read_ms(std::string_view name, std::chrono::milliseconds& out, std::uint64_t min,
                 std::uint64_t max) const {
        std::uint64_t value = static_cast<std::uint64_t>(out.count());
        read(name, value, min, max);
        out = std::chrono::milliseconds(static_cast<std::int64_t>(value));
    }

    void read(std::string_view name, std::vector<std::string>& out) const {
        if (const auto* value = find(name)) {
            if (!value->is_array()) {
                throw ConfigError(source_, key(name), "must be a list of strings");
            }
            out.clear();
            for (const auto& entry : *value) {
                if (!entry.is_string()) {
                    throw ConfigError(source_, key(name), "must be a list of strings");
                }
                out.push_back(entry.get<std::string>());
            }
        }
    }

   private:
    const std::string& source_;
    const nlohmann::json& object_;
    std::string path_;
};

constexpr std::uint64_t g_MAX_COUNT = 1'000'000;
constexpr std::uint64_t g_MAX_BYTES = 64ULL * 1024 * g_MIB;
constexpr std::uint64_t g_MAX_MS = 24ULL * 60 * 60 * 1000;

std::string read_secret_file(const std::filesystem::path& path, const std::string& key) {
    check_file_is_private(path, key);
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw ConfigError(path.string(), key, "cannot read the file");
    }
    std::ostringstream text;
    text << in.rdbuf();
    std::string value = text.str();
    if (!value.empty() && value.back() == '\n') {
        value.pop_back();
        if (!value.empty() && value.back() == '\r') {
            value.pop_back();
        }
    }
    return value;
}

/// Resolves `${NAME}` (a variable of the gateway's environment) and `file:PATH` (the file's
/// text); any other value is taken as it is.
std::string resolve_value(const std::string& source, const std::string& key, const std::string& value,
                          const EnvLookup& env, std::vector<std::string>& secrets) {
    if (value.size() > 3 && value.rfind("${", 0) == 0 && value.back() == '}') {
        const std::string name = value.substr(2, value.size() - 3);
        auto resolved = env(name);
        if (!resolved) {
            throw ConfigError(source, key, "the environment variable " + name + " is not set");
        }
        secrets.push_back(*resolved);
        return *resolved;
    }
    if (value.rfind("file:", 0) == 0) {
        std::filesystem::path path(value.substr(5));
        if (path.is_relative()) {
            path = std::filesystem::path(source).parent_path() / path;
        }
        std::string resolved = read_secret_file(path, key);
        secrets.push_back(resolved);
        return resolved;
    }
    return value;
}

/// The host of an `http://` or `https://` URL, without brackets around an IPv6 address.
std::string url_host(std::string_view url) {
    const auto scheme = url.find("://");
    if (scheme == std::string_view::npos) {
        return {};
    }
    url.remove_prefix(scheme + 3);
    url = url.substr(0, url.find_first_of("/?#"));
    if (const auto at = url.rfind('@'); at != std::string_view::npos) {
        url.remove_prefix(at + 1);
    }
    if (!url.empty() && url.front() == '[') {
        const auto close = url.find(']');
        return std::string(url.substr(1, close == std::string_view::npos ? close : close - 1));
    }
    return std::string(url.substr(0, url.find(':')));
}

/// @p value as a path, taken relative to the directory of the configuration file.
std::filesystem::path config_path(const std::string& source, const std::string& value) {
    std::filesystem::path path(value);
    if (path.is_relative()) {
        path = std::filesystem::path(source).parent_path() / path;
    }
    return path;
}

std::vector<std::filesystem::path> config_paths(const std::string& source,
                                                const std::vector<std::string>& values) {
    std::vector<std::filesystem::path> paths;
    paths.reserve(values.size());
    for (const auto& value : values) {
        paths.push_back(config_path(source, value));
    }
    return paths;
}

UpstreamTls parse_upstream_tls(const std::string& source, const Section& parent,
                               const nlohmann::json& value) {
    const Section section(source, value, parent.key("tls"),
                          {"system_roots", "ca_files", "certificate_file", "key_file", "server_name"});
    UpstreamTls tls;
    section.read("system_roots", tls.system_roots);
    std::vector<std::string> ca_files;
    section.read("ca_files", ca_files);
    tls.ca_files = config_paths(source, ca_files);
    std::string certificate;
    std::string key;
    section.read("certificate_file", certificate);
    section.read("key_file", key);
    if (certificate.empty() != key.empty()) {
        throw ConfigError(source, section.key(certificate.empty() ? "certificate_file" : "key_file"),
                          "certificate_file and key_file go together");
    }
    if (!certificate.empty()) {
        tls.certificate_file = config_path(source, certificate);
        tls.key_file = config_path(source, key);
    }
    section.read("server_name", tls.server_name);
    if (!tls.system_roots && tls.ca_files.empty()) {
        throw ConfigError(source, section.key("ca_files"),
                          "must name at least one file when system_roots is false");
    }
    return tls;
}

ListenTls parse_listen_tls(const std::string& source, const nlohmann::json& value) {
    const Section section(source, value, "listen.tls",
                          {"certificate_file", "key_file", "client_ca_files", "min_version"});
    std::string certificate;
    std::string key;
    section.read("certificate_file", certificate);
    section.read("key_file", key);
    if (certificate.empty() || key.empty()) {
        throw ConfigError(source, section.key(certificate.empty() ? "certificate_file" : "key_file"),
                          "is required");
    }
    ListenTls tls;
    tls.certificate_file = config_path(source, certificate);
    tls.key_file = config_path(source, key);
    std::vector<std::string> client_cas;
    section.read("client_ca_files", client_cas);
    tls.client_ca_files = config_paths(source, client_cas);
    std::string min_version = "1.2";
    section.read("min_version", min_version);
    if (min_version != "1.2" && min_version != "1.3") {
        throw ConfigError(source, section.key("min_version"), "must be \"1.2\" or \"1.3\"");
    }
    tls.tls13_only = min_version == "1.3";
    return tls;
}

constexpr std::size_t g_MIN_TOKEN_CHARS = 16;
constexpr std::size_t g_MAX_PRINCIPAL_CHARS = 128;
constexpr std::uint64_t g_MAX_LEEWAY_SECONDS = 300;

std::vector<ClientToken> parse_client_tokens(const std::string& source, const nlohmann::json& tokens,
                                             const EnvLookup& env, std::vector<std::string>& secrets) {
    if (!tokens.is_array() || tokens.empty()) {
        throw ConfigError(source, "auth.tokens", "must be a list of at least one token");
    }
    std::vector<ClientToken> parsed;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const Section entry(source, tokens[i], "auth.tokens[" + std::to_string(i) + "]",
                            {"principal", "token"});
        ClientToken token;
        entry.read("principal", token.principal);
        if (token.principal.empty() || token.principal.size() > g_MAX_PRINCIPAL_CHARS ||
            std::any_of(token.principal.begin(), token.principal.end(),
                        [](char c) { return c < 0x21 || c > 0x7e; })) {
            throw ConfigError(source, entry.key("principal"),
                              "must be 1 to 128 printable characters without spaces");
        }
        if (token.principal.rfind(g_OAUTH_PRINCIPAL_PREFIX, 0) == 0) {
            throw ConfigError(source, entry.key("principal"),
                              "must not start with \"oauth:\", which names OAuth principals");
        }
        std::string text;
        entry.read("token", text);
        token.token = resolve_value(source, entry.key("token"), text, env, secrets);
        if (token.token.size() < g_MIN_TOKEN_CHARS) {
            throw ConfigError(source, entry.key("token"), "must hold at least 16 characters");
        }
        if (!seen.insert(token.token).second) {
            throw ConfigError(source, entry.key("token"), "is the same as another token");
        }
        secrets.push_back(token.token);
        parsed.push_back(std::move(token));
    }
    return parsed;
}

/// Whether @p url is `https://`, or `http://` with a loopback host, and has no fragment.
bool is_fetchable_url(const std::string& url) {
    const bool https = url.rfind("https://", 0) == 0;
    if (!https && url.rfind("http://", 0) != 0) {
        return false;
    }
    const auto host = url_host(url);
    return !host.empty() && url.find('#') == std::string::npos && (https || is_loopback_host(host));
}

/// Whether @p scope is one scope token of RFC 6749 section 3.3.
bool is_scope_token(const std::string& scope) {
    return !scope.empty() && std::all_of(scope.begin(), scope.end(), [](char c) {
        return c >= 0x21 && c <= 0x7e && c != '"' && c != '\\';
    });
}

ClientOAuth parse_client_oauth(const std::string& source, const Section& auth,
                               const nlohmann::json& value) {
    const Section section(
        source, value, auth.key("oauth"),
        {"resource", "issuer", "audiences", "jwks_uri", "algorithms", "token_types", "scopes_supported",
         "required_scopes", "principal_claim", "leeway_seconds", "tls"});
    const std::string url_rule = "must be an https:// URL, or an http:// URL of a loopback host";
    ClientOAuth oauth;
    section.read("resource", oauth.resource);
    if (!is_fetchable_url(oauth.resource)) {
        throw ConfigError(source, section.key("resource"), url_rule);
    }
    section.read("issuer", oauth.issuer);
    if (!is_fetchable_url(oauth.issuer) || oauth.issuer.find('?') != std::string::npos) {
        throw ConfigError(source, section.key("issuer"), url_rule + ", without a query");
    }
    if (section.find("audiences") != nullptr) {
        section.read("audiences", oauth.audiences);
        if (oauth.audiences.empty() ||
            std::any_of(oauth.audiences.begin(), oauth.audiences.end(),
                        [](const std::string& audience) { return audience.empty(); })) {
            throw ConfigError(source, section.key("audiences"),
                              "must list at least one audience, none of them empty");
        }
    } else {
        oauth.audiences = {oauth.resource};
    }
    section.read("jwks_uri", oauth.jwks_uri);
    if (!oauth.jwks_uri.empty() && !is_fetchable_url(oauth.jwks_uri)) {
        throw ConfigError(source, section.key("jwks_uri"), url_rule);
    }
    oauth.algorithms.assign(g_OAUTH_ALGORITHMS.begin(), g_OAUTH_ALGORITHMS.end());
    section.read("algorithms", oauth.algorithms);
    if (oauth.algorithms.empty() ||
        std::any_of(oauth.algorithms.begin(), oauth.algorithms.end(), [](const std::string& name) {
            return std::find(g_OAUTH_ALGORITHMS.begin(), g_OAUTH_ALGORITHMS.end(), name) ==
                   g_OAUTH_ALGORITHMS.end();
        })) {
        std::string names;
        for (const auto name : g_OAUTH_ALGORITHMS) {
            names += (names.empty() ? "" : ", ") + std::string(name);
        }
        throw ConfigError(source, section.key("algorithms"), "must list algorithms from " + names);
    }
    oauth.token_types = {"at+jwt"};
    section.read("token_types", oauth.token_types);
    for (auto& type : oauth.token_types) {
        type = oauth_token_type(type);
    }
    if (oauth.token_types.empty() ||
        std::any_of(oauth.token_types.begin(), oauth.token_types.end(),
                    [](const std::string& type) { return type != "at+jwt" && type != "jwt"; })) {
        throw ConfigError(source, section.key("token_types"), "must list \"at+jwt\", \"JWT\" or both");
    }
    for (const auto* name : {"scopes_supported", "required_scopes"}) {
        auto& scopes = std::string_view(name) == "scopes_supported" ? oauth.scopes_supported
                                                                    : oauth.required_scopes;
        section.read(name, scopes);
        if (!std::all_of(scopes.begin(), scopes.end(), is_scope_token)) {
            throw ConfigError(source, section.key(name),
                              "must list scopes of printable characters without spaces or quotes");
        }
    }
    section.read("principal_claim", oauth.principal_claim);
    if (oauth.principal_claim.empty()) {
        throw ConfigError(source, section.key("principal_claim"), "must name a claim");
    }
    std::uint64_t leeway = static_cast<std::uint64_t>(oauth.leeway.count());
    section.read("leeway_seconds", leeway, 0, g_MAX_LEEWAY_SECONDS);
    oauth.leeway = std::chrono::seconds(static_cast<std::int64_t>(leeway));
    if (const auto* tls = section.find("tls")) {
        oauth.tls = parse_upstream_tls(source, section, *tls);
        if (!oauth.tls->server_name.empty()) {
            throw ConfigError(source, section.key("tls") + ".server_name", "applies only to upstreams");
        }
    }
    return oauth;
}

void parse_auth(const std::string& source, const nlohmann::json& value, const EnvLookup& env,
                Config& config) {
    const Section section(source, value, "auth", {"tokens", "oauth"});
    const auto* tokens = section.find("tokens");
    const auto* oauth = section.find("oauth");
    if (tokens == nullptr && oauth == nullptr) {
        throw ConfigError(source, "auth", "must hold tokens, oauth or both");
    }
    if (tokens != nullptr) {
        config.client_tokens = parse_client_tokens(source, *tokens, env, config.secrets);
    }
    if (oauth != nullptr) {
        config.client_oauth = parse_client_oauth(source, section, *oauth);
    }
}

UpstreamProtocol parse_protocol(const std::string& source, const std::string& key,
                                const std::string& text) {
    if (text == "auto") {
        return UpstreamProtocol::eAuto;
    }
    if (text == "modern") {
        return UpstreamProtocol::eModern;
    }
    if (text == "legacy") {
        return UpstreamProtocol::eLegacy;
    }
    throw ConfigError(source, key, "must be \"auto\", \"modern\" or \"legacy\"");
}

/// Whether @p origin is `http://` or `https://` and a host, with nothing after the authority.
bool is_origin(std::string_view origin) {
    const bool https = origin.rfind("https://", 0) == 0;
    if (!https && origin.rfind("http://", 0) != 0) {
        return false;
    }
    const auto authority = origin.substr(https ? 8 : 7);
    return !authority.empty() && authority.find_first_of("/?#@") == std::string_view::npos;
}

UpstreamOAuth parse_oauth(const std::string& source, const std::string& key,
                          const nlohmann::json& value, const EnvLookup& env,
                          std::vector<std::string>& secrets) {
    const Section section(source, value, key,
                          {"client_id", "client_secret", "private_key", "key_id", "method", "scope",
                           "authorization_servers"});
    UpstreamOAuth oauth;
    section.read("client_id", oauth.client_id);
    if (oauth.client_id.empty()) {
        throw ConfigError(source, section.key("client_id"), "is required");
    }
    const auto read_secret = [&](const char* name, std::string& out) {
        std::string text;
        section.read(name, text);
        if (section.find(name) == nullptr) {
            return;
        }
        out = resolve_value(source, section.key(name), text, env, secrets);
        if (out.empty()) {
            throw ConfigError(source, section.key(name), "is empty");
        }
        secrets.push_back(out);
    };
    read_secret("client_secret", oauth.client_secret);
    read_secret("private_key", oauth.private_key);
    if (oauth.client_secret.empty() == oauth.private_key.empty()) {
        throw ConfigError(source, key,
                          "needs either \"client_secret\" or \"private_key\", and not both");
    }
    section.read("key_id", oauth.key_id);
    if (!oauth.key_id.empty() && oauth.private_key.empty()) {
        throw ConfigError(source, section.key("key_id"), "applies only with \"private_key\"");
    }
    section.read("method", oauth.method);
    if (!oauth.method.empty()) {
        const bool secret_method =
            oauth.method == "client_secret_basic" || oauth.method == "client_secret_post";
        if (!secret_method && oauth.method != "private_key_jwt") {
            throw ConfigError(source, section.key("method"),
                              "must be \"client_secret_basic\", \"client_secret_post\" or "
                              "\"private_key_jwt\"");
        }
        if (secret_method == oauth.client_secret.empty()) {
            throw ConfigError(source, section.key("method"),
                              secret_method ? "needs \"client_secret\"" : "needs \"private_key\"");
        }
    }
    section.read("scope", oauth.scope);
    section.read("authorization_servers", oauth.authorization_servers);
    for (const auto& origin : oauth.authorization_servers) {
        if (!is_origin(origin)) {
            throw ConfigError(source, section.key("authorization_servers"),
                              "must list origins such as \"https://auth.example.com\", without a path");
        }
    }
    if (!oauth.private_key.empty()) {
        mcp::auth::PrivateKeyJwtConfig key;
        key.private_key_pem = oauth.private_key;
        try {
            (void)mcp::auth::choose_signing_algorithm(key, std::nullopt);
        } catch (const std::exception&) {
            throw ConfigError(source, section.key("private_key"),
                              "is not an RSA key of 2048 bits or more, or a P-256 EC key, in PEM");
        }
    }
    return oauth;
}

UpstreamConfig parse_upstream(const std::string& source, const std::string& id,
                              const nlohmann::json& value, const Config& config, const EnvLookup& env,
                              std::vector<std::string>& secrets) {
    const Section section(source, value, "upstreams." + id,
                          {"command", "env", "cwd", "stderr", "url", "bearer_token", "oauth", "tls",
                           "protocol", "required", "max_restarts", "clients", "max_inflight"});
    if (!is_valid_upstream_id(id)) {
        throw ConfigError(source, "upstreams." + id,
                          "an upstream id holds 1 to 32 characters from a-z, 0-9 and '-'");
    }
    UpstreamConfig upstream;
    upstream.id = id;
    section.read("command", upstream.command);
    section.read("url", upstream.url);
    if (upstream.command.empty() == upstream.url.empty()) {
        throw ConfigError(source, section.key(""), "needs either \"command\" or \"url\", and not both");
    }
    if (upstream.launched() && upstream.command.front().empty()) {
        throw ConfigError(source, section.key("command"), "the program name is empty");
    }
    if (upstream.launched()) {
        for (const char* key : {"bearer_token", "oauth", "tls"}) {
            if (section.find(key) != nullptr) {
                throw ConfigError(source, section.key(key), "applies only to an HTTP server");
            }
        }
    } else {
        const bool https = upstream.url.rfind("https://", 0) == 0;
        if (!https && upstream.url.rfind("http://", 0) != 0) {
            throw ConfigError(source, section.key("url"), "must be an http:// or https:// URL");
        }
        for (const char* key : {"env", "cwd", "stderr", "max_restarts"}) {
            if (section.find(key) != nullptr) {
                throw ConfigError(source, section.key(key),
                                  "applies only to a server the gateway launches");
            }
        }
        if (const auto* tls = section.find("tls")) {
            if (!https) {
                throw ConfigError(source, section.key("tls"), "applies only to an https:// URL");
            }
            upstream.tls = parse_upstream_tls(source, section, *tls);
        }
        std::string token;
        section.read("bearer_token", token);
        if (section.find("bearer_token") != nullptr) {
            upstream.bearer_token =
                resolve_value(source, section.key("bearer_token"), token, env, secrets);
            if (upstream.bearer_token.empty()) {
                throw ConfigError(source, section.key("bearer_token"), "is empty");
            }
            if (!https && !is_loopback_host(url_host(upstream.url))) {
                throw ConfigError(source, section.key("bearer_token"),
                                  "needs an https:// URL, or an http:// URL of a loopback host");
            }
            secrets.push_back(upstream.bearer_token);
        }
        if (const auto* oauth = section.find("oauth")) {
            if (section.find("bearer_token") != nullptr) {
                throw ConfigError(source, section.key("oauth"), "cannot be set with \"bearer_token\"");
            }
            if (!https && !is_loopback_host(url_host(upstream.url))) {
                throw ConfigError(source, section.key("oauth"),
                                  "needs an https:// URL, or an http:// URL of a loopback host");
            }
            upstream.oauth = parse_oauth(source, section.key("oauth"), *oauth, env, secrets);
        }
    }
    if (const auto* env_object = section.find("env")) {
        if (!env_object->is_object()) {
            throw ConfigError(source, section.key("env"), "must be an object of strings");
        }
        for (const auto& item : env_object->items()) {
            const std::string key = section.key("env") + "." + item.key();
            if (!item.value().is_string()) {
                throw ConfigError(source, key, "must be a string");
            }
            if (item.key().empty() || item.key().find('=') != std::string::npos) {
                throw ConfigError(source, key, "is not a valid variable name");
            }
            upstream.env[item.key()] =
                resolve_value(source, key, item.value().get<std::string>(), env, secrets);
        }
    }
    std::string cwd;
    section.read("cwd", cwd);
    if (!cwd.empty()) {
        upstream.cwd = cwd;
    }
    std::string stderr_mode = "discard";
    section.read("stderr", stderr_mode);
    if (stderr_mode != "discard" && stderr_mode != "log") {
        throw ConfigError(source, section.key("stderr"), "must be \"discard\" or \"log\"");
    }
    upstream.log_stderr = stderr_mode == "log";
    std::string protocol = "auto";
    section.read("protocol", protocol);
    upstream.protocol = parse_protocol(source, section.key("protocol"), protocol);
    section.read("required", upstream.required);
    section.read("max_restarts", upstream.max_restarts, 0, 1000);
    // A launched server keeps its state in its process, so a second process would split it:
    // a launched server gets one session unless its entry asks for more.
    upstream.clients = upstream.launched() ? 1 : config.clients_per_upstream;
    section.read("clients", upstream.clients, 1, 16);
    upstream.max_inflight = std::min(config.max_inflight_per_upstream, config.max_inflight_calls);
    section.read("max_inflight", upstream.max_inflight, 1, g_MAX_COUNT);
    return upstream;
}

}  // namespace

bool is_loopback_host(const std::string& host) {
    if (host == "localhost") {
        return true;
    }
    std::string_view address = host;
    if (address.size() > 2 && address.front() == '[' && address.back() == ']') {
        address = address.substr(1, address.size() - 2);
    }
    boost::system::error_code error;
    const auto parsed = boost::asio::ip::make_address(std::string(address), error);
    return !error && parsed.is_loopback();
}

double memory_bound_bytes(std::size_t inflight_calls, double amplification, std::size_t message_cap) {
    return static_cast<double>(inflight_calls) * amplification * static_cast<double>(message_cap);
}

void check_memory_budget(const Config& config, std::size_t message_cap) {
    const double bound =
        memory_bound_bytes(config.max_inflight_calls, config.amplification, message_cap);
    if (bound > static_cast<double>(config.memory_budget_bytes)) {
        std::ostringstream text;
        text.precision(1);
        text << std::fixed << config.max_inflight_calls << " calls x " << config.amplification << " x "
             << static_cast<double>(message_cap) / static_cast<double>(g_MIB)
             << " MiB = " << bound / static_cast<double>(g_MIB)
             << " MiB exceeds limits.memory_budget_bytes ("
             << static_cast<double>(config.memory_budget_bytes) / static_cast<double>(g_MIB)
             << " MiB); lower limits.max_inflight_calls or limits.max_result_bytes";
        throw ConfigError(config.source, "limits.max_inflight_calls", text.str());
    }
}

Config parse_config(const nlohmann::json& document, const std::string& source, const EnvLookup& env) {
    Config config;
    config.source = source;
    const Section root(source, document, "",
                       {"listen", "admin", "auth", "io_threads", "log_level", "limits", "upstreams"});

    if (const auto* listen = root.find("listen")) {
        const Section section(
            source, *listen, "listen",
            {"host", "port", "insecure_bind", "allowed_origins", "allowed_hosts", "tls"});
        section.read("host", config.listen_host);
        if (const auto* tls = section.find("tls")) {
            config.listen_tls = parse_listen_tls(source, *tls);
        }
        section.read("port", config.listen_port, 0, 65535);
        section.read("insecure_bind", config.insecure_bind);
        section.read("allowed_origins", config.allowed_origins);
        section.read("allowed_hosts", config.allowed_hosts);
    }
    if (const auto* admin = root.find("admin")) {
        const Section section(source, *admin, "admin", {"enabled", "host", "port", "insecure_bind"});
        section.read("enabled", config.admin_enabled);
        section.read("host", config.admin_host);
        section.read("port", config.admin_port, 0, 65535);
        section.read("insecure_bind", config.admin_insecure_bind);
    }
    if (const auto* auth = root.find("auth")) {
        parse_auth(source, *auth, env, config);
    }
    root.read("io_threads", config.io_threads, 1, 64);
    root.read("log_level", config.log_level);
    if (config.log_level != "debug" && config.log_level != "info" && config.log_level != "warn" &&
        config.log_level != "error") {
        throw ConfigError(source, "log_level", "must be \"debug\", \"info\", \"warn\" or \"error\"");
    }
    if (const auto* limits = root.find("limits")) {
        const Section section(source, *limits, "limits",
                              {"clients_per_upstream",
                               "max_inflight_calls",
                               "max_inflight_per_upstream",
                               "max_result_bytes",
                               "amplification",
                               "memory_budget_bytes",
                               "max_catalog_items",
                               "max_catalog_bytes",
                               "max_entry_bytes",
                               "max_description_chars",
                               "max_stdio_children",
                               "page_size",
                               "call_timeout_ms",
                               "drain_timeout_ms",
                               "upstream_close_timeout_ms",
                               "shutdown_timeout_ms",
                               "restart_backoff_initial_ms",
                               "restart_backoff_max_ms",
                               "circuit_failure_threshold",
                               "circuit_open_ms"});
        section.read("clients_per_upstream", config.clients_per_upstream, 1, 16);
        section.read("max_inflight_calls", config.max_inflight_calls, 1, g_MAX_COUNT);
        section.read("max_inflight_per_upstream", config.max_inflight_per_upstream, 1, g_MAX_COUNT);
        section.read("max_result_bytes", config.max_result_bytes, g_KIB, g_MAX_BYTES);
        section.read("amplification", config.amplification, 1.0, 1000.0);
        section.read("memory_budget_bytes", config.memory_budget_bytes, g_MIB, g_MAX_BYTES);
        section.read("max_catalog_items", config.max_catalog_items, 1, g_MAX_COUNT);
        section.read("max_catalog_bytes", config.max_catalog_bytes, g_KIB, g_MAX_BYTES);
        section.read("max_entry_bytes", config.max_entry_bytes, 256, g_MAX_BYTES);
        section.read("max_description_chars", config.max_description_chars, 1, g_MAX_COUNT);
        section.read("max_stdio_children", config.max_stdio_children, 1, 4096);
        section.read("page_size", config.page_size, 0, g_MAX_COUNT);
        section.read_ms("call_timeout_ms", config.call_timeout, 1, g_MAX_MS);
        section.read_ms("drain_timeout_ms", config.drain_timeout, 0, g_MAX_MS);
        section.read_ms("upstream_close_timeout_ms", config.upstream_close_timeout, 0, g_MAX_MS);
        section.read_ms("shutdown_timeout_ms", config.shutdown_timeout, 1, g_MAX_MS);
        section.read_ms("restart_backoff_initial_ms", config.restart_backoff_initial, 1, g_MAX_MS);
        section.read_ms("restart_backoff_max_ms", config.restart_backoff_max, 1, g_MAX_MS);
        section.read("circuit_failure_threshold", config.circuit_failure_threshold, 1, g_MAX_COUNT);
        section.read_ms("circuit_open_ms", config.circuit_open_time, 1, g_MAX_MS);
    }
    if (config.restart_backoff_max < config.restart_backoff_initial) {
        throw ConfigError(source, "limits.restart_backoff_max_ms",
                          "must not be below restart_backoff_initial_ms");
    }
    if (config.drain_timeout + config.upstream_close_timeout >= config.shutdown_timeout) {
        throw ConfigError(source, "limits.shutdown_timeout_ms",
                          "must be longer than drain_timeout_ms plus upstream_close_timeout_ms");
    }

    const auto* upstreams = root.find("upstreams");
    if (upstreams == nullptr || !upstreams->is_object() || upstreams->empty()) {
        throw ConfigError(source, "upstreams", "must be an object naming at least one upstream");
    }
    for (const auto& item : upstreams->items()) {
        config.upstreams.push_back(
            parse_upstream(source, item.key(), item.value(), config, env, config.secrets));
    }

    std::size_t children = 0;
    for (const auto& upstream : config.upstreams) {
        if (upstream.launched()) {
            children += upstream.clients;
        }
    }
    if (children > config.max_stdio_children) {
        throw ConfigError(source, "limits.max_stdio_children",
                          "the launched upstreams need " + std::to_string(children) +
                              " processes, more than " + std::to_string(config.max_stdio_children));
    }

    if (!is_loopback_host(config.listen_host) && !config.insecure_bind && !config.secured()) {
        throw ConfigError(source, "listen.host",
                          "a non-loopback address needs listen.tls with auth.tokens or auth.oauth, "
                          "or listen.insecure_bind: true");
    }
    if (config.admin_enabled && !is_loopback_host(config.admin_host) && !config.admin_insecure_bind) {
        throw ConfigError(source, "admin.host",
                          "a non-loopback address needs admin.insecure_bind: true");
    }
    check_memory_budget(config, config.response_cap_bytes());
    return config;
}

Config load_config_file(const std::filesystem::path& path, const EnvLookup& env) {
    check_file_is_private(path, "");
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw ConfigError(path.string(), "", "cannot read the file");
    }
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(in);
    } catch (const nlohmann::json::parse_error& error) {
        throw ConfigError(path.string(), "", std::string("not valid JSON: ") + error.what());
    }
    return parse_config(document, path.string(), env);
}

std::string oauth_token_type(std::string type) {
    std::transform(type.begin(), type.end(), type.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    constexpr std::string_view prefix = "application/";
    if (type.rfind(prefix, 0) == 0) {
        type.erase(0, prefix.size());
    }
    return type;
}

}  // namespace junction
