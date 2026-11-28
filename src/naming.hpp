#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace junction {

/// What separates an upstream id from the name the upstream gave a tool or prompt.
inline constexpr std::string_view g_NAME_SEPARATOR = "__";

/// The longest name the gateway lists, the limit the protocol sets for tool names.
inline constexpr std::size_t g_MAX_NAME_LENGTH = 128;

/// The longest upstream id.
inline constexpr std::size_t g_MAX_UPSTREAM_ID_LENGTH = 32;

/// What a listed name may hold.
enum class NameRule {
    /// A tool name: A-Z, a-z, 0-9, `_`, `-` and `.`, as the protocol and the SDK require.
    eTool,
    /// A prompt name: any text without control characters.
    ePrompt,
};

/// Whether @p id can name an upstream: 1 to 32 characters from a-z, 0-9 and `-`. An id holds
/// no underscore, so the first `__` of a listed name always ends the id.
bool is_valid_upstream_id(std::string_view id);

/// `<upstream>__<name>`, or nothing when @p name is empty, holds a character @p rule refuses,
/// or the result would be longer than g_MAX_NAME_LENGTH.
std::optional<std::string> join_name(std::string_view upstream, std::string_view name,
                                     NameRule rule = NameRule::eTool);

/// A listed name split into the upstream id and the upstream's own name.
struct SplitName {
    std::string_view upstream;
    std::string_view name;
};

/// Splits @p joined at its first `__`; nothing when it holds none or the id is not valid.
std::optional<SplitName> split_name(std::string_view joined);

}  // namespace junction
