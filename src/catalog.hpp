#pragma once

#include <mcp/protocol/prompts.hpp>
#include <mcp/protocol/resources.hpp>
#include <mcp/protocol/tools.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace junction {

class Logger;

/// Bounds on what one upstream may list.
struct CatalogLimits {
    std::size_t max_items = 5000;
    std::size_t max_bytes = 8 * 1024 * 1024;
    std::size_t max_entry_bytes = 64 * 1024;
    std::size_t max_description_chars = 2048;
};

/// An upstream's list broke a bound the gateway does not cut through: the upstream is not used.
class CatalogError : public std::runtime_error {
   public:
    using std::runtime_error::runtime_error;
};

struct ToolEntry {
    mcp::Tool tool;             ///< As listed by the gateway: renamed, without output schema.
    std::string original_name;  ///< The upstream's name for it.
};

struct PromptEntry {
    mcp::Prompt prompt;
    std::string original_name;
};

struct ResourceEntry {
    mcp::Resource resource;    ///< As listed by the gateway: with its mapped URI.
    std::string original_uri;  ///< The upstream's URI for it.
};

struct ResourceTemplateEntry {
    mcp::ResourceTemplate resource_template;  ///< As listed by the gateway: with its mapped template.
    std::string original_template;            ///< The upstream's URI template.
};

/// What one upstream lists, ready to register.
struct Catalog {
    std::vector<ToolEntry> tools;
    std::vector<PromptEntry> prompts;
    std::vector<ResourceEntry> resources;
    std::vector<ResourceTemplateEntry> templates;
    std::size_t excluded = 0;  ///< Entries left out.
    std::size_t trimmed = 0;   ///< Descriptions cut to the limit.
    std::size_t bytes = 0;     ///< Size of the pages read.

    [[nodiscard]] std::size_t items() const {
        return tools.size() + prompts.size() + resources.size() + templates.size();
    }

    /// The listed names and URIs, sorted, to tell whether two reads listed the same entries.
    [[nodiscard]] std::vector<std::string> fingerprint() const;
};

/// Turns the pages an upstream lists into a Catalog: each entry is renamed for the gateway,
/// checked against the limits, and left out with a count when it cannot be listed.
class CatalogBuilder {
   public:
    CatalogBuilder(std::string upstream_id, CatalogLimits limits, Logger* logger = nullptr);

    /// Counts a page of @p bytes; throws CatalogError past `max_bytes`.
    void add_page(std::size_t bytes);

    /// Adds one entry of a tools/list page. Throws CatalogError past `max_items`.
    void add_tool(const nlohmann::json& entry);
    void add_prompt(const nlohmann::json& entry);
    void add_resource(const nlohmann::json& entry);
    void add_resource_template(const nlohmann::json& entry);

    /// Counts a tool the SDK client left out of the page it returned.
    void count_excluded() { ++catalog_.excluded; }

    [[nodiscard]] Catalog finish() && { return std::move(catalog_); }

   private:
    bool admit_entry(const nlohmann::json& entry, std::string_view kind);
    void skip(std::string_view kind, std::string_view name, std::string_view reason);
    void trim(std::optional<std::string>& description);
    void count_item();

    std::string upstream_;
    CatalogLimits limits_;
    Logger* logger_;
    Catalog catalog_;
    std::set<std::string, std::less<>> listed_;
};

/// Removes the `x-mcp-header` annotations from a tool's input schema, wherever `properties`
/// reaches: the gateway does not ask its own clients to mirror arguments in headers.
void strip_header_annotations(nlohmann::json& schema);

/// Cuts @p text to at most @p max_chars UTF-8 characters, at a character boundary; returns
/// whether it cut.
bool cut_to_chars(std::string& text, std::size_t max_chars);

}  // namespace junction
