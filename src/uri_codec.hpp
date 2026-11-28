#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace junction {

/// The scheme of the resource URIs the gateway lists.
inline constexpr std::string_view g_RESOURCE_URI_SCHEME = "mcpj://";

/// The URI the gateway lists for the resource @p original of upstream @p upstream:
/// `mcpj://<upstream>/<original, percent-encoded>`. Every byte outside A-Z, a-z, 0-9, `-`, `.`,
/// `_` and `~` is encoded, so the original comes back unchanged whatever it holds.
std::string encode_resource_uri(std::string_view upstream, std::string_view original);

/// A listed resource URI taken apart.
struct DecodedResourceUri {
    std::string upstream;
    std::string original;
};

/// The upstream and original URI of @p uri, or nothing when @p uri is not one
/// encode_resource_uri() produces: another scheme, an invalid upstream id, or an encoding that
/// is not the one encode_resource_uri() writes.
std::optional<DecodedResourceUri> decode_resource_uri(std::string_view uri);

}  // namespace junction
