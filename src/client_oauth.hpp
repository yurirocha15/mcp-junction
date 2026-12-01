#pragma once

#include "auth.hpp"
#include "config.hpp"

#include <mcp/core/async_fwd.hpp>
#include <mcp/transport/http_types.hpp>
#include <mcp/transport/tls.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcp::auth {
class OAuthHttpClient;
}

namespace junction {

class Logger;
class Metrics;

/// Checks the OAuth access tokens clients send: JWTs (RFC 9068) that a key of the issuer's JWKS
/// signs, issued by the configured issuer for one of the gateway's audiences. A token it accepted
/// is remembered until it expires, so the same token again costs no signature check.
///
/// The keys are fetched when a check first needs them, again for a key ID they do not hold, and
/// again once they are an hour old; at most ten fetches start in a minute. A check that needs keys
/// while none can be fetched throws, which the transport answers 500 rather than 401, so clients
/// are not sent to authorize again while the issuer is out of reach.
class ClientTokenChecker : public std::enable_shared_from_this<ClientTokenChecker> {
   public:
    ClientTokenChecker(ClientOAuth settings, std::shared_ptr<const mcp::TlsClientContext> tls,
                       Logger& logger, Metrics& metrics);
    ~ClientTokenChecker();

    ClientTokenChecker(const ClientTokenChecker&) = delete;
    ClientTokenChecker& operator=(const ClientTokenChecker&) = delete;

    /// Fetches the issuer's metadata and keys on @p executor from now on.
    void start(const mcp::Executor& executor);
    /// Ends the fetches in flight and refuses new ones.
    void stop();

    /// Accepts @p token when @p table holds it, with every required scope, or when it is a valid
    /// access token, naming its principal and scopes; refuses it otherwise. @p table may be null.
    mcp::Task<mcp::TokenValidation> check(std::string token, std::shared_ptr<const TokenTable> table);

    /// The protected resource metadata the gateway publishes.
    [[nodiscard]] mcp::ProtectedResourceMetadataConfig metadata() const;

    /// The keys currently held.
    [[nodiscard]] std::size_t key_count() const;

   private:
    struct Key;
    struct KeySet;
    struct Job;
    struct Accepted {
        std::string principal;
        std::vector<std::string> scopes;
        std::chrono::system_clock::time_point expires;
    };
    struct Remembered {
        Accepted accepted;
        std::list<std::string>::iterator order;
    };
    struct FetchOutcome {
        std::shared_ptr<const KeySet> keys;
        std::string error;
    };
    enum class Step {
        eDone,
        eFetch,
        eWait
    };

    mcp::Task<mcp::TokenValidation> run(std::shared_ptr<Job> job);
    /// Checks the job's token against the keys held and stores the answer in the job; false when
    /// keys fetched anew may answer it.
    bool verify(Job& job, bool refreshed);
    Accepted accept(Job& job);
    static mcp::TokenValidation accepted_validation(const Accepted& accepted);
    mcp::TokenValidation refuse(const std::string& reason);

    /// Waits until a fetch finished after the job last looked at the keys, starting one when none
    /// runs and the limit allows it. Returns at once when no fetch may start.
    mcp::Task<void> refresh(std::shared_ptr<Job> job);
    Step next_step(std::uint64_t seen_fetches);
    void finish_fetch(const FetchOutcome& outcome);
    mcp::Task<std::shared_ptr<const KeySet>> fetch();
    /// A client for one fetch, which stop() aborts while it runs.
    std::shared_ptr<mcp::auth::OAuthHttpClient> start_fetch();
    mcp::Task<void> discover_jwks_uri(std::shared_ptr<mcp::auth::OAuthHttpClient> http);
    bool use_metadata(mcp::auth::OAuthHttpClient& http, const nlohmann::json& document,
                      const std::string& url, std::string& failures);
    [[nodiscard]] std::shared_ptr<const KeySet> parse_keys(const nlohmann::json& document);
    [[nodiscard]] std::optional<Key> make_key(const nlohmann::json& jwk) const;
    /// Lets @p http reach the issuer and @p jwks_uri.
    void configure_fetches(mcp::auth::OAuthHttpClient& http, const std::string& jwks_uri) const;

    [[nodiscard]] std::shared_ptr<const KeySet> keys() const;
    [[nodiscard]] std::string jwks_uri() const;
    [[nodiscard]] std::optional<Accepted> remembered(const std::string& digest);
    void remember(const std::string& digest, const Accepted& accepted);

    const ClientOAuth settings_;
    const std::shared_ptr<const mcp::TlsClientContext> tls_;
    Logger& logger_;
    Metrics& metrics_;

    /// Forgets the running fetch's client when the fetch ends.
    class ActiveFetch {
       public:
        explicit ActiveFetch(ClientTokenChecker& checker) : checker_(checker) {}
        ~ActiveFetch();
        ActiveFetch(const ActiveFetch&) = delete;
        ActiveFetch& operator=(const ActiveFetch&) = delete;

       private:
        ClientTokenChecker& checker_;
    };

    mutable std::mutex mutex_;
    std::optional<mcp::Executor> executor_;
    /// The client of the fetch that runs, if one does.
    std::shared_ptr<mcp::auth::OAuthHttpClient> active_;
    std::string jwks_uri_;
    std::shared_ptr<const KeySet> keys_;
    /// Fetches finished, done or failed.
    std::uint64_t fetches_ = 0;
    bool fetching_ = false;
    bool stopped_ = false;
    /// When the fetches of the last minute started.
    std::deque<std::chrono::steady_clock::time_point> fetch_starts_;
    std::unordered_map<std::string, Remembered> remembered_;
    std::list<std::string> order_;
};

}  // namespace junction
