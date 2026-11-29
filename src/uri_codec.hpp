#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace junction {

/// The prefix of the resource URIs and URI templates the gateway lists.
inline constexpr std::string_view g_RESOURCE_URI_SCHEME = "mcpj:";

/// The URI the gateway lists for the resource @p original of upstream @p upstream:
/// `mcpj:<upstream>:<original>`. The original follows the prefix unchanged, so a template listed
/// this way expands to the URI the upstream's own template expands to, behind the same prefix.
std::string encode_resource_uri(std::string_view upstream, std::string_view original);

/// A listed resource URI taken apart.
struct DecodedResourceUri {
    std::string upstream;
    std::string original;
};

/// The upstream and original URI of @p uri, or nothing when @p uri does not start with `mcpj:`,
/// a valid upstream id and `:`, or names no original URI after them.
std::optional<DecodedResourceUri> decode_resource_uri(std::string_view uri);

}  // namespace junction
