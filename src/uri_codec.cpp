#include "uri_codec.hpp"

#include "naming.hpp"

namespace junction {

std::string encode_resource_uri(std::string_view upstream, std::string_view original) {
    std::string uri;
    uri.reserve(g_RESOURCE_URI_SCHEME.size() + upstream.size() + 1 + original.size());
    uri.append(g_RESOURCE_URI_SCHEME);
    uri.append(upstream);
    uri.push_back(':');
    uri.append(original);
    return uri;
}

std::optional<DecodedResourceUri> decode_resource_uri(std::string_view uri) {
    if (uri.substr(0, g_RESOURCE_URI_SCHEME.size()) != g_RESOURCE_URI_SCHEME) {
        return std::nullopt;
    }
    uri.remove_prefix(g_RESOURCE_URI_SCHEME.size());
    const auto colon = uri.find(':');
    if (colon == std::string_view::npos || colon + 1 == uri.size() ||
        !is_valid_upstream_id(uri.substr(0, colon))) {
        return std::nullopt;
    }
    return DecodedResourceUri{std::string(uri.substr(0, colon)), std::string(uri.substr(colon + 1))};
}

}  // namespace junction
