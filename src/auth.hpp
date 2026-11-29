#pragma once

#include "config.hpp"

#include <mcp/transport/http_types.hpp>

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace junction {

/// The client tokens of the configuration, kept as SHA-256 digests and compared in constant
/// time, so neither a token nor its length shows in how long a check takes.
class TokenTable {
   public:
    explicit TokenTable(const std::vector<ClientToken>& tokens);

    /// Accepts @p token when it is one of the table's, naming its principal.
    [[nodiscard]] mcp::TokenValidation check(std::string_view token) const;

   private:
    using Digest = std::array<unsigned char, 32>;
    struct Entry {
        Digest digest;
        std::string principal;
    };
    std::vector<Entry> entries_;
};

}  // namespace junction
