#include "uri_codec.hpp"

#include "naming.hpp"

namespace junction {

namespace {

constexpr std::string_view g_HEX_DIGITS = "0123456789ABCDEF";

bool is_unreserved(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '.' || c == '_' || c == '~';
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

}  // namespace

std::string encode_resource_uri(std::string_view upstream, std::string_view original) {
    std::string uri;
    uri.reserve(g_RESOURCE_URI_SCHEME.size() + upstream.size() + 1 + original.size() * 3);
    uri.append(g_RESOURCE_URI_SCHEME);
    uri.append(upstream);
    uri.push_back('/');
    for (const char c : original) {
        if (is_unreserved(c)) {
            uri.push_back(c);
        } else {
            const auto byte = static_cast<unsigned char>(c);
            uri.push_back('%');
            uri.push_back(g_HEX_DIGITS[byte >> 4U]);
            uri.push_back(g_HEX_DIGITS[byte & 0x0FU]);
        }
    }
    return uri;
}

std::optional<DecodedResourceUri> decode_resource_uri(std::string_view uri) {
    if (uri.substr(0, g_RESOURCE_URI_SCHEME.size()) != g_RESOURCE_URI_SCHEME) {
        return std::nullopt;
    }
    uri.remove_prefix(g_RESOURCE_URI_SCHEME.size());
    const auto slash = uri.find('/');
    if (slash == std::string_view::npos || !is_valid_upstream_id(uri.substr(0, slash))) {
        return std::nullopt;
    }
    DecodedResourceUri decoded;
    decoded.upstream = std::string(uri.substr(0, slash));
    const std::string_view encoded = uri.substr(slash + 1);
    decoded.original.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        const char c = encoded[i];
        if (is_unreserved(c)) {
            decoded.original.push_back(c);
            continue;
        }
        if (c != '%' || i + 2 >= encoded.size()) {
            return std::nullopt;
        }
        const int high = hex_value(encoded[i + 1]);
        const int low = hex_value(encoded[i + 2]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        const auto byte = static_cast<char>((high << 4) | low);
        // An encoded unreserved character is not what encode_resource_uri() writes.
        if (is_unreserved(byte)) {
            return std::nullopt;
        }
        decoded.original.push_back(byte);
        i += 2;
    }
    return decoded;
}

}  // namespace junction
