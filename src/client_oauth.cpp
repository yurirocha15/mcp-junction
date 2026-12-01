#include "client_oauth.hpp"

#include "log.hpp"
#include "metrics.hpp"

#include <jwt-cpp/traits/nlohmann-json/defaults.h>
#include <mcp/auth/metadata_policy.hpp>
#include <mcp/auth/oauth_http_client.hpp>
#include <mcp/core/async.hpp>

#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace junction {

namespace {

using Verifier = jwt::verifier<jwt::default_clock, jwt::traits::nlohmann_json>;
using Decoded = jwt::decoded_jwt<jwt::traits::nlohmann_json>;

/// Longer tokens are refused before they are read.
constexpr std::size_t g_MAX_TOKEN_CHARS = 16 * g_KIB;
/// The deepest nesting of arrays and objects a token's header or claims may hold.
constexpr std::size_t g_MAX_CLAIM_DEPTH = 16;
/// Accepted tokens remembered at once; the least recently used is forgotten first.
constexpr std::size_t g_MAX_REMEMBERED = 10000;
/// Keys taken from one JWKS; the rest are left out.
constexpr std::size_t g_MAX_KEYS = 64;
constexpr std::size_t g_MAX_METADATA_BYTES = 256 * g_KIB;
constexpr std::size_t g_MAX_PRINCIPAL_CHARS = 256;
/// Fetches of the keys started within a minute, at most; a token whose key ID they lack is
/// refused without a fetch once the limit is reached.
constexpr std::size_t g_MAX_FETCHES_PER_MINUTE = 10;
/// After a failed fetch, with no keys held, the next waits this long.
constexpr std::chrono::seconds g_RETRY_AFTER_FAILURE{5};
/// Keys this old are fetched again; until a fetch succeeds the old keys stay in use.
constexpr std::chrono::hours g_KEYS_MAX_AGE{1};
/// How often a check that waits for another's fetch looks again, and for how long.
constexpr std::chrono::milliseconds g_FETCH_POLL{20};
constexpr std::chrono::seconds g_FETCH_WAIT{60};

constexpr std::array<std::string_view, 6> g_RSA_ALGORITHMS = {"RS256", "RS384", "RS512",
                                                              "PS256", "PS384", "PS512"};

/// A token the gateway refuses, with the reason it logs.
class Refused : public std::runtime_error {
   public:
    using std::runtime_error::runtime_error;
};

std::string sha256(std::string_view text) {
    std::string digest(32, '\0');
    unsigned int size = 0;
    if (EVP_Digest(text.data(), text.size(), reinterpret_cast<unsigned char*>(digest.data()), &size,
                   EVP_sha256(), nullptr) != 1 ||
        size != digest.size()) {
        throw std::runtime_error("SHA-256 is not available");
    }
    return digest;
}

/// Whether the arrays and objects of JSON text @p text nest deeper than @p max, counting only
/// brackets outside strings.
bool nests_deeper(std::string_view text, std::size_t max) {
    std::size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (const char character : text) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (character == '\\') {
                escaped = true;
            } else if (character == '"') {
                in_string = false;
            }
            continue;
        }
        if (character == '"') {
            in_string = true;
        } else if (character == '[' || character == '{') {
            if (++depth > max) {
                return true;
            }
        } else if ((character == ']' || character == '}') && depth > 0) {
            --depth;
        }
    }
    return false;
}

std::string base64url_decode(std::string_view part) {
    try {
        return jwt::base::decode<jwt::alphabet::base64url>(
            jwt::base::pad<jwt::alphabet::base64url>(std::string(part)));
    } catch (const std::exception&) {
        throw Refused("the token is not three base64url parts");
    }
}

/// Refuses a token that is not three parts, or whose header or claims nest deeper than a token
/// needs: the JWT library copies claims recursively.
void check_shape(const std::string& token) {
    const auto first = token.find('.');
    const auto second = first == std::string::npos ? first : token.find('.', first + 1);
    if (second == std::string::npos || token.find('.', second + 1) != std::string::npos) {
        throw Refused("the token is not three base64url parts");
    }
    const std::string_view text(token);
    for (const auto part : {text.substr(0, first), text.substr(first + 1, second - first - 1)}) {
        if (nests_deeper(base64url_decode(part), g_MAX_CLAIM_DEPTH)) {
            throw Refused("the token's JSON nests too deep");
        }
    }
}

/// The member @p name of @p object when it is a string, else empty.
std::string string_member(const nlohmann::json& object, const char* name) {
    const auto it = object.find(name);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

/// The PEM public key of a raw Ed25519 key (RFC 8410).
std::string ed25519_pem(const std::string& raw) {
    if (raw.size() != 32) {
        throw std::runtime_error("an Ed25519 key holds 32 bytes");
    }
    static constexpr std::array<unsigned char, 12> g_PREFIX = {0x30, 0x2a, 0x30, 0x05, 0x06, 0x03,
                                                               0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
    std::string der(g_PREFIX.begin(), g_PREFIX.end());
    der += raw;
    return "-----BEGIN PUBLIC KEY-----\n" + jwt::base::encode<jwt::alphabet::base64>(der) +
           "\n-----END PUBLIC KEY-----\n";
}

void allow(Verifier& verifier, std::string_view algorithm, const std::string& pem) {
    if (algorithm == "RS256") {
        verifier.allow_algorithm(jwt::algorithm::rs256(pem));
    } else if (algorithm == "RS384") {
        verifier.allow_algorithm(jwt::algorithm::rs384(pem));
    } else if (algorithm == "RS512") {
        verifier.allow_algorithm(jwt::algorithm::rs512(pem));
    } else if (algorithm == "PS256") {
        verifier.allow_algorithm(jwt::algorithm::ps256(pem));
    } else if (algorithm == "PS384") {
        verifier.allow_algorithm(jwt::algorithm::ps384(pem));
    } else if (algorithm == "PS512") {
        verifier.allow_algorithm(jwt::algorithm::ps512(pem));
    } else if (algorithm == "ES256") {
        verifier.allow_algorithm(jwt::algorithm::es256(pem));
    } else if (algorithm == "ES384") {
        verifier.allow_algorithm(jwt::algorithm::es384(pem));
    } else if (algorithm == "ES512") {
        verifier.allow_algorithm(jwt::algorithm::es512(pem));
    } else if (algorithm == "EdDSA") {
        verifier.allow_algorithm(jwt::algorithm::ed25519(pem));
    }
}

bool contains(const std::vector<std::string>& list, std::string_view value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

/// The well-known URLs of the issuer's metadata: RFC 8414 first, then OpenID Connect discovery.
std::vector<std::string> metadata_urls(const std::string& issuer) {
    const auto authority = issuer.find("://") + 3;
    const auto path_start = issuer.find('/', authority);
    const std::string origin = issuer.substr(0, path_start);
    std::string path = path_start == std::string::npos ? std::string() : issuer.substr(path_start);
    while (!path.empty() && path.back() == '/') {
        path.pop_back();
    }
    return {origin + "/.well-known/oauth-authorization-server" + path,
            origin + path + "/.well-known/openid-configuration"};
}

void split_scopes(const std::string& text, std::vector<std::string>& scopes) {
    std::size_t start = 0;
    while (start < text.size()) {
        const auto end = std::min(text.find(' ', start), text.size());
        if (end > start) {
            scopes.push_back(text.substr(start, end - start));
        }
        start = end + 1;
    }
}

}  // namespace

struct ClientTokenChecker::Key {
    std::string id;
    std::vector<std::string> algorithms;
    Verifier verifier;
};

struct ClientTokenChecker::KeySet {
    std::vector<Key> keys;
    std::chrono::steady_clock::time_point fetched;
};

struct ClientTokenChecker::Job {
    std::shared_ptr<ClientTokenChecker> checker;
    std::string token;
    std::shared_ptr<const TokenTable> table;
    std::string digest;
    std::unique_ptr<Decoded> decoded;
    /// Fetches finished when the job last looked at the keys.
    std::uint64_t seen_fetches = 0;
    mcp::TokenValidation answer{false};
};

ClientTokenChecker::ClientTokenChecker(ClientOAuth settings,
                                       std::shared_ptr<const mcp::TlsClientContext> tls, Logger& logger,
                                       Metrics& metrics)
    : settings_(std::move(settings)),
      tls_(std::move(tls)),
      logger_(logger),
      metrics_(metrics),
      jwks_uri_(settings_.jwks_uri) {}

ClientTokenChecker::~ClientTokenChecker() = default;

void ClientTokenChecker::start(const mcp::Executor& executor) {
    std::scoped_lock lock(mutex_);
    executor_ = executor;
}

void ClientTokenChecker::configure_fetches(mcp::auth::OAuthHttpClient& http,
                                           const std::string& jwks_uri) const {
    mcp::auth::MetadataFetchPolicy policy;
    for (const auto& url : {settings_.issuer, jwks_uri}) {
        if (url.empty()) {
            continue;
        }
        const auto origin = mcp::auth::metadata_url_origin(url);
        if (!origin.empty() && !contains(policy.allowed_origins, origin)) {
            policy.allowed_origins.push_back(origin);
        }
        if (url.rfind("http://", 0) == 0) {
            policy.allow_plain_http_loopback = true;
        }
    }
    policy.max_response_bytes = g_MAX_METADATA_BYTES;
    http.configure(std::move(policy), {}, tls_);
}

void ClientTokenChecker::stop() {
    std::shared_ptr<mcp::auth::OAuthHttpClient> active;
    {
        std::scoped_lock lock(mutex_);
        stopped_ = true;
        active = active_;
    }
    if (active) {
        active->abort_pending();
    }
}

mcp::Task<mcp::TokenValidation> ClientTokenChecker::check(std::string token,
                                                          std::shared_ptr<const TokenTable> table) {
    auto job = std::make_shared<Job>();
    job->checker = shared_from_this();
    job->token = std::move(token);
    job->table = std::move(table);
    return run(std::move(job));
}

mcp::Task<mcp::TokenValidation> ClientTokenChecker::run(std::shared_ptr<Job> job) {
    if (!verify(*job, false)) {
        co_await refresh(job);
        if (!keys()) {
            throw std::runtime_error("the OAuth issuer's keys could not be fetched");
        }
        verify(*job, true);
    }
    co_return std::move(job->answer);
}

bool ClientTokenChecker::verify(Job& job, bool refreshed) {
    try {
        if (!refreshed) {
            if (job.table) {
                auto configured = job.table->check(job.token);
                if (configured.accepted) {
                    // A configured token holds every scope the gateway requires.
                    configured.scopes = settings_.required_scopes;
                    job.answer = std::move(configured);
                    return true;
                }
            }
            if (job.token.size() > g_MAX_TOKEN_CHARS) {
                throw Refused("the token is longer than " + std::to_string(g_MAX_TOKEN_CHARS) +
                              " characters");
            }
            job.digest = sha256(job.token);
            if (const auto known = remembered(job.digest)) {
                job.answer = accepted_validation(*known);
                return true;
            }
            check_shape(job.token);
            job.decoded = std::make_unique<Decoded>(jwt::decode<jwt::traits::nlohmann_json>(job.token));
            const nlohmann::json header(job.decoded->get_header_json());
            const auto algorithm = string_member(header, "alg");
            if (!contains(settings_.algorithms, algorithm)) {
                throw Refused("the token's algorithm is not accepted");
            }
            const auto type = header.contains("typ") ? oauth_token_type(string_member(header, "typ"))
                                                     : std::string("jwt");
            if (!contains(settings_.token_types, type)) {
                throw Refused("the token's type is not accepted");
            }
        }
        std::shared_ptr<const KeySet> set;
        {
            std::scoped_lock lock(mutex_);
            set = keys_;
            job.seen_fetches = fetches_;
        }
        if (!set) {
            return false;
        }
        if (!refreshed && std::chrono::steady_clock::now() - set->fetched > g_KEYS_MAX_AGE) {
            return false;
        }
        const Decoded& decoded = *job.decoded;
        const nlohmann::json header(decoded.get_header_json());
        const auto key_id = string_member(header, "kid");
        const auto algorithm = string_member(header, "alg");
        std::vector<const Key*> candidates;
        for (const auto& key : set->keys) {
            if (header.contains("kid") ? key.id == key_id : contains(key.algorithms, algorithm)) {
                candidates.push_back(&key);
            }
        }
        if (candidates.empty()) {
            if (!refreshed) {
                return false;
            }
            throw Refused(header.contains("kid") ? "no key of the issuer has the token's key ID"
                                                 : "no key of the issuer fits the token");
        }
        std::error_code failure;
        bool verified = false;
        for (const auto* key : candidates) {
            std::error_code error;
            key->verifier.verify(decoded, error);
            if (!error) {
                verified = true;
                break;
            }
            if (!failure) {
                failure = error;
            }
        }
        if (!verified) {
            throw Refused("the token failed its check: " + failure.message());
        }
        job.answer = accepted_validation(accept(job));
    } catch (const Refused& refused) {
        job.answer = refuse(refused.what());
    } catch (const std::exception& error) {
        job.answer = refuse(std::string("the token cannot be read: ") + error.what());
    }
    return true;
}

ClientTokenChecker::Accepted ClientTokenChecker::accept(Job& job) {
    const nlohmann::json claims(job.decoded->get_payload_json());
    if (!job.decoded->has_expires_at()) {
        throw Refused("the token has no exp claim");
    }
    bool audience = false;
    if (const auto it = claims.find("aud"); it != claims.end()) {
        if (it->is_string()) {
            audience = contains(settings_.audiences, it->get<std::string>());
        } else if (it->is_array()) {
            audience = std::any_of(it->begin(), it->end(), [this](const nlohmann::json& entry) {
                return entry.is_string() && contains(settings_.audiences, entry.get<std::string>());
            });
        }
    }
    if (!audience) {
        throw Refused("the token is not issued for this gateway's audience");
    }
    const auto principal = string_member(claims, settings_.principal_claim.c_str());
    if (principal.empty() || principal.size() > g_MAX_PRINCIPAL_CHARS ||
        std::any_of(principal.begin(), principal.end(),
                    [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; })) {
        throw Refused("the token's " + settings_.principal_claim + " claim does not name a principal");
    }
    Accepted accepted;
    accepted.principal = std::string(g_OAUTH_PRINCIPAL_PREFIX) + principal;
    accepted.expires = job.decoded->get_expires_at();
    if (const auto it = claims.find("scope"); it != claims.end() && it->is_string()) {
        split_scopes(it->get<std::string>(), accepted.scopes);
    }
    if (const auto it = claims.find("scp"); it != claims.end()) {
        if (it->is_string()) {
            split_scopes(it->get<std::string>(), accepted.scopes);
        } else if (it->is_array()) {
            for (const auto& entry : *it) {
                if (entry.is_string()) {
                    accepted.scopes.push_back(entry.get<std::string>());
                }
            }
        }
    }
    std::sort(accepted.scopes.begin(), accepted.scopes.end());
    accepted.scopes.erase(std::unique(accepted.scopes.begin(), accepted.scopes.end()),
                          accepted.scopes.end());
    remember(job.digest, accepted);
    return accepted;
}

mcp::TokenValidation ClientTokenChecker::accepted_validation(const Accepted& accepted) {
    mcp::TokenValidation validation(true, accepted.principal);
    validation.scopes = accepted.scopes;
    return validation;
}

mcp::TokenValidation ClientTokenChecker::refuse(const std::string& reason) {
    metrics_.auth_failed();
    logger_.debug("oauth_token_refused", {{"reason", reason}});
    return mcp::TokenValidation(false);
}

ClientTokenChecker::Step ClientTokenChecker::next_step(std::uint64_t seen_fetches) {
    std::scoped_lock lock(mutex_);
    if (stopped_ || !executor_ || fetches_ > seen_fetches) {
        return Step::eDone;
    }
    if (fetching_) {
        return Step::eWait;
    }
    const auto now = std::chrono::steady_clock::now();
    while (!fetch_starts_.empty() && now - fetch_starts_.front() >= std::chrono::minutes(1)) {
        fetch_starts_.pop_front();
    }
    if (fetch_starts_.size() >= g_MAX_FETCHES_PER_MINUTE ||
        (!keys_ && !fetch_starts_.empty() && now - fetch_starts_.back() < g_RETRY_AFTER_FAILURE)) {
        return Step::eDone;
    }
    fetching_ = true;
    fetch_starts_.push_back(now);
    return Step::eFetch;
}

mcp::Task<void> ClientTokenChecker::refresh(std::shared_ptr<Job> job) {
    const auto deadline = std::chrono::steady_clock::now() + g_FETCH_WAIT;
    for (;;) {
        const auto step = next_step(job->seen_fetches);
        if (step == Step::eDone) {
            co_return;
        }
        if (step == Step::eFetch) {
            auto outcome = std::make_shared<FetchOutcome>();
            try {
                outcome->keys = co_await fetch();
            } catch (const std::exception& error) {
                outcome->error = error.what();
            }
            finish_fetch(*outcome);
            co_return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            co_return;
        }
        auto timer =
            std::make_shared<boost::asio::steady_timer>(co_await boost::asio::this_coro::executor);
        timer->expires_after(g_FETCH_POLL);
        boost::system::error_code ignored;
        co_await timer->async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
}

void ClientTokenChecker::finish_fetch(const FetchOutcome& outcome) {
    std::string uri;
    std::size_t count = 0;
    {
        std::scoped_lock lock(mutex_);
        fetching_ = false;
        ++fetches_;
        if (outcome.keys) {
            keys_ = outcome.keys;
            count = outcome.keys->keys.size();
        }
        uri = jwks_uri_;
    }
    metrics_.oauth_keys_fetched(outcome.keys != nullptr);
    if (outcome.keys) {
        logger_.info("oauth_keys_fetched", {{"jwks_uri", uri}, {"keys", count}});
    } else {
        logger_.warn("oauth_keys_failed", {{"issuer", settings_.issuer}, {"error", outcome.error}});
    }
}

mcp::Task<std::shared_ptr<const ClientTokenChecker::KeySet>> ClientTokenChecker::fetch() {
    // A client per fetch: the event loop it runs on ends with the listener, and nothing of the
    // client may outlive it.
    auto http = start_fetch();
    const ActiveFetch active(*this);
    if (jwks_uri().empty()) {
        co_await discover_jwks_uri(http);
    }
    auto uri = std::make_shared<std::string>(jwks_uri());
    const nlohmann::json document = co_await http->get_json(*uri);
    co_return parse_keys(document);
}

std::shared_ptr<mcp::auth::OAuthHttpClient> ClientTokenChecker::start_fetch() {
    std::scoped_lock lock(mutex_);
    if (stopped_ || !executor_) {
        throw std::runtime_error("the gateway is stopping");
    }
    auto http = std::make_shared<mcp::auth::OAuthHttpClient>(*executor_);
    configure_fetches(*http, jwks_uri_);
    active_ = http;
    return http;
}

ClientTokenChecker::ActiveFetch::~ActiveFetch() {
    std::scoped_lock lock(checker_.mutex_);
    checker_.active_.reset();
}

mcp::Task<void> ClientTokenChecker::discover_jwks_uri(
    std::shared_ptr<mcp::auth::OAuthHttpClient> http) {
    auto urls = std::make_shared<std::vector<std::string>>(metadata_urls(settings_.issuer));
    auto failures = std::make_shared<std::string>();
    for (std::size_t i = 0; i < urls->size(); ++i) {
        nlohmann::json document;
        try {
            document = co_await http->get_json((*urls)[i]);
        } catch (const std::exception& error) {
            failures->append((failures->empty() ? "" : "; ") + (*urls)[i] + ": " + error.what());
            continue;
        }
        if (use_metadata(*http, document, (*urls)[i], *failures)) {
            co_return;
        }
    }
    throw std::runtime_error("the issuer's metadata names no usable jwks_uri (" + *failures + ")");
}

bool ClientTokenChecker::use_metadata(mcp::auth::OAuthHttpClient& http, const nlohmann::json& document,
                                      const std::string& url, std::string& failures) {
    const auto note = [&](const std::string& problem) {
        failures.append((failures.empty() ? "" : "; ") + url + ": " + problem);
        return false;
    };
    if (!document.is_object() || string_member(document, "issuer") != settings_.issuer) {
        return note("it names another issuer");
    }
    const auto uri = string_member(document, "jwks_uri");
    const bool https = uri.rfind("https://", 0) == 0;
    const bool loopback_http =
        uri.rfind("http://", 0) == 0 && settings_.issuer.rfind("http://", 0) == 0 &&
        mcp::auth::metadata_url_origin(uri) == mcp::auth::metadata_url_origin(settings_.issuer);
    if (!https && !loopback_http) {
        return note("its jwks_uri is not an https:// URL");
    }
    configure_fetches(http, uri);
    std::scoped_lock lock(mutex_);
    jwks_uri_ = uri;
    return true;
}

std::shared_ptr<const ClientTokenChecker::KeySet> ClientTokenChecker::parse_keys(
    const nlohmann::json& document) {
    const auto list = document.is_object() ? document.find("keys") : document.end();
    if (!document.is_object() || list == document.end() || !list->is_array()) {
        throw std::runtime_error("the JWKS has no keys list");
    }
    auto set = std::make_shared<KeySet>();
    set->fetched = std::chrono::steady_clock::now();
    for (const auto& jwk : *list) {
        if (set->keys.size() == g_MAX_KEYS) {
            logger_.warn("oauth_keys_truncated", {{"kept", g_MAX_KEYS}});
            break;
        }
        const auto id = jwk.is_object() ? string_member(jwk, "kid") : std::string();
        try {
            if (auto key = make_key(jwk)) {
                set->keys.push_back(std::move(*key));
            }
        } catch (const std::exception& error) {
            logger_.warn("oauth_key_skipped", {{"kid", id}, {"error", error.what()}});
        }
    }
    if (set->keys.empty()) {
        throw std::runtime_error("the JWKS holds no signing key the gateway accepts");
    }
    return set;
}

std::optional<ClientTokenChecker::Key> ClientTokenChecker::make_key(const nlohmann::json& jwk) const {
    if (!jwk.is_object()) {
        return std::nullopt;
    }
    if (const auto use = string_member(jwk, "use"); jwk.contains("use") && use != "sig") {
        return std::nullopt;
    }
    if (const auto ops = jwk.find("key_ops"); ops != jwk.end()) {
        if (!ops->is_array() || std::find(ops->begin(), ops->end(), "verify") == ops->end()) {
            return std::nullopt;
        }
    }
    const auto type = string_member(jwk, "kty");
    const auto named = string_member(jwk, "alg");
    std::vector<std::string> algorithms;
    std::string pem;
    if (type == "RSA") {
        for (const auto name : g_RSA_ALGORITHMS) {
            algorithms.emplace_back(name);
        }
        pem = jwt::helper::create_public_key_from_rsa_components(string_member(jwk, "n"),
                                                                 string_member(jwk, "e"));
    } else if (type == "EC") {
        const auto curve = string_member(jwk, "crv");
        const char* algorithm = curve == "P-256"   ? "ES256"
                                : curve == "P-384" ? "ES384"
                                : curve == "P-521" ? "ES512"
                                                   : nullptr;
        if (algorithm == nullptr) {
            return std::nullopt;
        }
        algorithms.emplace_back(algorithm);
        pem = jwt::helper::create_public_key_from_ec_components(curve, string_member(jwk, "x"),
                                                                string_member(jwk, "y"));
    } else if (type == "OKP" && string_member(jwk, "crv") == "Ed25519") {
        algorithms.emplace_back("EdDSA");
        pem = ed25519_pem(base64url_decode(string_member(jwk, "x")));
    } else {
        return std::nullopt;
    }
    if (jwk.contains("alg")) {
        if (!contains(algorithms, named)) {
            throw std::runtime_error("its alg does not fit its key type");
        }
        algorithms = {named};
    }
    algorithms.erase(std::remove_if(algorithms.begin(), algorithms.end(),
                                    [this](const std::string& name) {
                                        return !contains(settings_.algorithms, name);
                                    }),
                     algorithms.end());
    if (algorithms.empty()) {
        return std::nullopt;
    }
    Key key{string_member(jwk, "kid"), algorithms,
            jwt::verify<jwt::default_clock, jwt::traits::nlohmann_json>(jwt::default_clock{})
                .with_issuer(settings_.issuer)
                .leeway(static_cast<std::size_t>(settings_.leeway.count()))};
    for (const auto& algorithm : algorithms) {
        allow(key.verifier, algorithm, pem);
    }
    return key;
}

std::shared_ptr<const ClientTokenChecker::KeySet> ClientTokenChecker::keys() const {
    std::scoped_lock lock(mutex_);
    return keys_;
}

std::string ClientTokenChecker::jwks_uri() const {
    std::scoped_lock lock(mutex_);
    return jwks_uri_;
}

std::size_t ClientTokenChecker::key_count() const {
    const auto set = keys();
    return set ? set->keys.size() : 0;
}

std::optional<ClientTokenChecker::Accepted> ClientTokenChecker::remembered(const std::string& digest) {
    std::scoped_lock lock(mutex_);
    const auto it = remembered_.find(digest);
    if (it == remembered_.end()) {
        return std::nullopt;
    }
    if (std::chrono::system_clock::now() > it->second.accepted.expires + settings_.leeway) {
        order_.erase(it->second.order);
        remembered_.erase(it);
        return std::nullopt;
    }
    order_.splice(order_.begin(), order_, it->second.order);
    return it->second.accepted;
}

void ClientTokenChecker::remember(const std::string& digest, const Accepted& accepted) {
    std::scoped_lock lock(mutex_);
    if (const auto it = remembered_.find(digest); it != remembered_.end()) {
        it->second.accepted = accepted;
        order_.splice(order_.begin(), order_, it->second.order);
        return;
    }
    order_.push_front(digest);
    remembered_.emplace(digest, Remembered{accepted, order_.begin()});
    if (remembered_.size() > g_MAX_REMEMBERED) {
        remembered_.erase(order_.back());
        order_.pop_back();
    }
}

mcp::ProtectedResourceMetadataConfig ClientTokenChecker::metadata() const {
    mcp::ProtectedResourceMetadataConfig metadata;
    metadata.resource = settings_.resource;
    metadata.authorization_servers = {settings_.issuer};
    metadata.scopes_supported = settings_.scopes_supported;
    return metadata;
}

}  // namespace junction
