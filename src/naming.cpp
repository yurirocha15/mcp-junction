#include "naming.hpp"

#include <algorithm>

namespace junction {

namespace {

bool is_tool_name_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-' || c == '.';
}

bool is_control_char(char c) {
    const auto byte = static_cast<unsigned char>(c);
    return byte < 0x20 || byte == 0x7f;
}

}  // namespace

bool is_valid_upstream_id(std::string_view id) {
    if (id.empty() || id.size() > g_MAX_UPSTREAM_ID_LENGTH) {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

std::optional<std::string> join_name(std::string_view upstream, std::string_view name, NameRule rule) {
    if (name.empty() || upstream.size() + g_NAME_SEPARATOR.size() + name.size() > g_MAX_NAME_LENGTH) {
        return std::nullopt;
    }
    const bool allowed = rule == NameRule::eTool
                             ? std::all_of(name.begin(), name.end(), is_tool_name_char)
                             : std::none_of(name.begin(), name.end(), is_control_char);
    if (!allowed) {
        return std::nullopt;
    }
    std::string joined;
    joined.reserve(upstream.size() + g_NAME_SEPARATOR.size() + name.size());
    joined.append(upstream);
    joined.append(g_NAME_SEPARATOR);
    joined.append(name);
    return joined;
}

std::optional<SplitName> split_name(std::string_view joined) {
    const auto separator = joined.find(g_NAME_SEPARATOR);
    if (separator == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view upstream = joined.substr(0, separator);
    const std::string_view name = joined.substr(separator + g_NAME_SEPARATOR.size());
    if (!is_valid_upstream_id(upstream) || name.empty()) {
        return std::nullopt;
    }
    return SplitName{upstream, name};
}

}  // namespace junction
