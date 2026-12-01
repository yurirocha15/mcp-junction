#include "test_issuer.hpp"

#include <jwt-cpp/traits/nlohmann-json/defaults.h>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <atomic>
#include <mutex>
#include <stdexcept>

namespace junction::test {

namespace {

using Traits = jwt::traits::nlohmann_json;

struct KeyDelete {
    void operator()(EVP_PKEY* key) const { EVP_PKEY_free(key); }
};
struct BioDelete {
    void operator()(BIO* bio) const { BIO_free(bio); }
};
struct BigNumDelete {
    void operator()(BIGNUM* number) const { BN_free(number); }
};
using Key = std::unique_ptr<EVP_PKEY, KeyDelete>;

void check(bool ok, const char* what) {
    if (!ok) {
        throw std::runtime_error(std::string("test issuer: ") + what);
    }
}

std::string private_pem(EVP_PKEY* key) {
    std::unique_ptr<BIO, BioDelete> bio(BIO_new(BIO_s_mem()));
    check(bio != nullptr, "BIO_new");
    check(PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) == 1,
          "PEM_write_bio_PrivateKey");
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(size));
}

/// The big-endian bytes of the key's @p name parameter, @p width long when it is not zero.
std::string number(EVP_PKEY* key, const char* name, int width = 0) {
    BIGNUM* raw = nullptr;
    check(EVP_PKEY_get_bn_param(key, name, &raw) == 1, name);
    std::unique_ptr<BIGNUM, BigNumDelete> value(raw);
    std::string bytes(static_cast<std::size_t>(width > 0 ? width : BN_num_bytes(value.get())), '\0');
    check(BN_bn2binpad(value.get(), reinterpret_cast<unsigned char*>(bytes.data()),
                       static_cast<int>(bytes.size())) >= 0,
          "BN_bn2binpad");
    return bytes;
}

}  // namespace

std::string base64url(const std::string& bytes) {
    return jwt::base::trim<jwt::alphabet::base64url>(
        jwt::base::encode<jwt::alphabet::base64url>(bytes));
}

SigningKey make_signing_key(const std::string& id, const std::string& algorithm) {
    SigningKey signing;
    signing.id = id;
    signing.algorithm = algorithm;
    Key key;
    if (algorithm == "RS256" || algorithm == "PS256") {
        key.reset(EVP_RSA_gen(2048));
        check(key != nullptr, "EVP_RSA_gen");
        signing.jwk = {{"kty", "RSA"},
                       {"n", base64url(number(key.get(), OSSL_PKEY_PARAM_RSA_N))},
                       {"e", base64url(number(key.get(), OSSL_PKEY_PARAM_RSA_E))}};
    } else if (algorithm == "ES256") {
        key.reset(EVP_EC_gen("P-256"));
        check(key != nullptr, "EVP_EC_gen");
        signing.jwk = {{"kty", "EC"},
                       {"crv", "P-256"},
                       {"x", base64url(number(key.get(), OSSL_PKEY_PARAM_EC_PUB_X, 32))},
                       {"y", base64url(number(key.get(), OSSL_PKEY_PARAM_EC_PUB_Y, 32))}};
    } else if (algorithm == "EdDSA") {
        key.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
        check(key != nullptr, "EVP_PKEY_Q_keygen");
        std::string raw(32, '\0');
        std::size_t size = raw.size();
        check(EVP_PKEY_get_raw_public_key(key.get(), reinterpret_cast<unsigned char*>(raw.data()),
                                          &size) == 1,
              "EVP_PKEY_get_raw_public_key");
        signing.jwk = {{"kty", "OKP"}, {"crv", "Ed25519"}, {"x", base64url(raw)}};
    } else {
        throw std::invalid_argument("test issuer: no key for " + algorithm);
    }
    signing.jwk["kid"] = id;
    signing.jwk["alg"] = algorithm;
    signing.jwk["use"] = "sig";
    signing.private_pem = private_pem(key.get());
    return signing;
}

struct TestIssuer::State {
    Metadata metadata = Metadata::eRfc8414;
    std::string issuer;
    std::atomic<bool> failing{false};
    std::atomic<std::uint64_t> key_fetches{0};
    mutable std::mutex mutex;
    nlohmann::json keys = nlohmann::json::array();
};

TestIssuer::TestIssuer(Metadata metadata) : state_(std::make_shared<State>()) {
    state_->metadata = metadata;
    state_->issuer = "http://127.0.0.1:" + std::to_string(server_.port());
    server_.set_http_responder(
        [state = state_](const ScriptedUpstream::Request& request) -> std::optional<ScriptedReply> {
            ScriptedReply reply;
            const auto document = [&] {
                return nlohmann::json{
                    {"issuer",
                     state->metadata == Metadata::eOtherIssuer ? "http://127.0.0.1:1" : state->issuer},
                    {"jwks_uri", state->issuer + "/keys"},
                    {"token_endpoint", state->issuer + "/token"}}
                    .dump();
            };
            if (request.target == "/keys") {
                state->key_fetches.fetch_add(1);
                if (state->failing.load()) {
                    reply.status = 500;
                    reply.body = R"({"error":"unavailable"})";
                    return reply;
                }
                std::scoped_lock lock(state->mutex);
                reply.body = nlohmann::json{{"keys", state->keys}}.dump();
                return reply;
            }
            const bool rfc8414 = request.target == "/.well-known/oauth-authorization-server";
            const bool openid = request.target == "/.well-known/openid-configuration";
            if ((rfc8414 && (state->metadata == Metadata::eRfc8414 ||
                             state->metadata == Metadata::eOtherIssuer)) ||
                (openid && state->metadata == Metadata::eOpenId)) {
                reply.body = document();
                return reply;
            }
            if (rfc8414 || openid) {
                reply.status = 404;
                reply.body = "{}";
                return reply;
            }
            return std::nullopt;
        });
}

std::string TestIssuer::issuer() const { return state_->issuer; }

void TestIssuer::publish(const std::vector<SigningKey>& keys) {
    auto list = nlohmann::json::array();
    for (const auto& key : keys) {
        list.push_back(key.jwk);
    }
    std::scoped_lock lock(state_->mutex);
    state_->keys = std::move(list);
}

void TestIssuer::set_failing(bool failing) { state_->failing.store(failing); }

std::uint64_t TestIssuer::key_fetches() const { return state_->key_fetches.load(); }

nlohmann::json TestIssuer::claims(const std::string& audience, const std::string& subject,
                                  std::chrono::seconds lifetime) const {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    return {{"iss", issuer()},
            {"aud", audience},
            {"sub", subject},
            {"iat", now},
            {"exp", now + lifetime.count()}};
}

std::string TestIssuer::sign(const SigningKey& key, const nlohmann::json& claims,
                             const std::string& type) {
    auto builder = jwt::create<Traits>();
    if (!type.empty()) {
        builder.set_type(type);
    }
    builder.set_key_id(key.id);
    for (const auto& [name, value] : claims.items()) {
        builder.set_payload_claim(name, jwt::basic_claim<Traits>(value));
    }
    if (key.algorithm == "RS256") {
        return builder.sign(jwt::algorithm::rs256("", key.private_pem));
    }
    if (key.algorithm == "PS256") {
        return builder.sign(jwt::algorithm::ps256("", key.private_pem));
    }
    if (key.algorithm == "ES256") {
        return builder.sign(jwt::algorithm::es256("", key.private_pem));
    }
    return builder.sign(jwt::algorithm::ed25519("", key.private_pem));
}

}  // namespace junction::test
