#pragma once

#include "scripted_upstream.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace junction::test {

/// A key the test issuer signs access tokens with, and the public JWK it publishes.
struct SigningKey {
    std::string id;
    /// The JOSE algorithm the key signs with: RS256, PS256, ES256 or EdDSA.
    std::string algorithm;
    std::string private_pem;
    nlohmann::json jwk;
};

/// A new key for @p algorithm: RSA for RS256 and PS256, P-256 for ES256, Ed25519 for EdDSA.
SigningKey make_signing_key(const std::string& id, const std::string& algorithm);

/// An OAuth issuer on 127.0.0.1 over plain HTTP: it serves its metadata and its keys, and signs
/// access tokens with them.
class TestIssuer {
   public:
    /// Where the issuer's metadata is served.
    enum class Metadata {
        eRfc8414,      ///< At the RFC 8414 well-known URL.
        eOpenId,       ///< At the OpenID Connect discovery URL only.
        eOtherIssuer,  ///< At the RFC 8414 URL, naming another issuer.
        eNone,         ///< Nowhere.
    };

    explicit TestIssuer(Metadata metadata = Metadata::eRfc8414);

    /// The issuer identifier, `http://127.0.0.1:<port>`.
    [[nodiscard]] std::string issuer() const;
    [[nodiscard]] std::string jwks_uri() const { return issuer() + "/keys"; }

    /// Publishes @p keys in the JWKS.
    void publish(const std::vector<SigningKey>& keys);
    /// Answers the JWKS with 500 while @p failing.
    void set_failing(bool failing);
    /// JWKS requests answered so far.
    [[nodiscard]] std::uint64_t key_fetches() const;

    /// The claims of a token for @p audience naming @p subject: iss, aud, sub, iat and exp.
    [[nodiscard]] nlohmann::json claims(const std::string& audience, const std::string& subject,
                                        std::chrono::seconds lifetime = std::chrono::hours(1)) const;
    /// A token of @p claims that @p key signs, with the header's `typ` set to @p type unless it is
    /// empty and its `kid` set to the key's ID.
    [[nodiscard]] static std::string sign(const SigningKey& key, const nlohmann::json& claims,
                                          const std::string& type = "at+jwt");

   private:
    struct State;
    std::shared_ptr<State> state_;
    ScriptedUpstream server_;
};

/// The base64url text of @p bytes, without padding.
std::string base64url(const std::string& bytes);

}  // namespace junction::test
