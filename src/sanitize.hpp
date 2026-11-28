#pragma once

#include <nlohmann/json.hpp>

#include <string_view>

namespace junction {

/// Removes from an upstream's result the members that describe the upstream's own answer, so a
/// client never mistakes them for the gateway's: `resultType`, `cacheScope`, `ttlMs` and the
/// upstream's `io.modelcontextprotocol/serverInfo` under `_meta`. Other `_meta` members stay.
/// The gateway's server adds its own members for the client's protocol revision.
void sanitize_result(nlohmann::json& result);

/// Maps the `uri` of each item of a resources/read result's `contents` to the URI the gateway
/// lists for it, so the client is never shown an upstream URI it could not read through the
/// gateway.
void map_content_uris(nlohmann::json& result, std::string_view upstream);

}  // namespace junction
