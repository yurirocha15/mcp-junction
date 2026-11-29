#include "auth.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <stdexcept>

namespace junction {

namespace {

std::array<unsigned char, 32> sha256(std::string_view text) {
    std::array<unsigned char, 32> digest{};
    unsigned int size = 0;
    if (EVP_Digest(text.data(), text.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1 ||
        size != digest.size()) {
        throw std::runtime_error("SHA-256 failed");
    }
    return digest;
}

}  // namespace

TokenTable::TokenTable(const std::vector<ClientToken>& tokens) {
    entries_.reserve(tokens.size());
    for (const auto& token : tokens) {
        entries_.push_back({sha256(token.token), token.principal});
    }
}

mcp::TokenValidation TokenTable::check(std::string_view token) const {
    const auto digest = sha256(token);
    // Every entry is compared, so the time taken does not tell which one matched.
    const Entry* match = nullptr;
    for (const auto& entry : entries_) {
        if (CRYPTO_memcmp(entry.digest.data(), digest.data(), digest.size()) == 0) {
            match = &entry;
        }
    }
    if (match == nullptr) {
        return {false};
    }
    return {true, match->principal};
}

}  // namespace junction
