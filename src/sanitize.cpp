#include "sanitize.hpp"

#include "uri_codec.hpp"

namespace junction {

void sanitize_result(nlohmann::json& result) {
    if (!result.is_object()) {
        return;
    }
    result.erase("resultType");
    result.erase("cacheScope");
    result.erase("ttlMs");
    const auto meta = result.find("_meta");
    if (meta != result.end() && meta->is_object()) {
        meta->erase("io.modelcontextprotocol/serverInfo");
        if (meta->empty()) {
            result.erase(meta);
        }
    }
}

void map_content_uris(nlohmann::json& result, std::string_view upstream) {
    if (!result.is_object()) {
        return;
    }
    const auto contents = result.find("contents");
    if (contents == result.end() || !contents->is_array()) {
        return;
    }
    for (auto& item : *contents) {
        if (!item.is_object()) {
            continue;
        }
        const auto uri = item.find("uri");
        if (uri != item.end() && uri->is_string()) {
            *uri = encode_resource_uri(upstream, uri->get_ref<const std::string&>());
        }
    }
}

}  // namespace junction
