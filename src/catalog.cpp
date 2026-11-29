#include "catalog.hpp"

#include "log.hpp"
#include "naming.hpp"
#include "uri_codec.hpp"

#include <algorithm>

namespace junction {

std::vector<std::string> Catalog::fingerprint() const {
    std::vector<std::string> names;
    names.reserve(items());
    for (const auto& entry : tools) {
        names.push_back("tool:" + entry.tool.name);
    }
    for (const auto& entry : prompts) {
        names.push_back("prompt:" + entry.prompt.name);
    }
    for (const auto& entry : resources) {
        names.push_back("resource:" + entry.resource.uri);
    }
    for (const auto& entry : templates) {
        names.push_back("template:" + entry.resource_template.uriTemplate);
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool cut_to_chars(std::string& text, std::size_t max_chars) {
    std::size_t chars = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        // A byte that does not continue a multi-byte sequence starts a character.
        if ((static_cast<unsigned char>(text[i]) & 0xC0U) != 0x80U) {
            if (chars == max_chars) {
                text.resize(i);
                return true;
            }
            ++chars;
        }
    }
    return false;
}

void strip_header_annotations(nlohmann::json& schema) {
    if (!schema.is_object()) {
        return;
    }
    schema.erase("x-mcp-header");
    const auto properties = schema.find("properties");
    if (properties != schema.end() && properties->is_object()) {
        for (auto& property : properties->items()) {
            strip_header_annotations(property.value());
        }
    }
}

CatalogBuilder::CatalogBuilder(std::string upstream_id, CatalogLimits limits, Logger* logger)
    : upstream_(std::move(upstream_id)), limits_(limits), logger_(logger) {}

void CatalogBuilder::add_page(std::size_t bytes) {
    catalog_.bytes += bytes;
    if (catalog_.bytes > limits_.max_bytes) {
        throw CatalogError("upstream " + upstream_ + " lists more than " +
                           std::to_string(limits_.max_bytes) + " bytes (limits.max_catalog_bytes)");
    }
}

void CatalogBuilder::count_item() {
    if (catalog_.items() >= limits_.max_items) {
        throw CatalogError("upstream " + upstream_ + " lists more than " +
                           std::to_string(limits_.max_items) + " entries (limits.max_catalog_items)");
    }
}

void CatalogBuilder::skip(std::string_view kind, std::string_view name, std::string_view reason) {
    ++catalog_.excluded;
    if (logger_ != nullptr) {
        logger_->warn("catalog_entry_skipped",
                      {{"upstream", upstream_}, {"kind", kind}, {"name", name}, {"reason", reason}});
    }
}

void CatalogBuilder::trim(std::optional<std::string>& description) {
    if (description && cut_to_chars(*description, limits_.max_description_chars)) {
        ++catalog_.trimmed;
    }
}

bool CatalogBuilder::admit_entry(const nlohmann::json& entry, std::string_view kind) {
    if (!entry.is_object()) {
        skip(kind, "", "not an object");
        return false;
    }
    if (entry.dump().size() > limits_.max_entry_bytes) {
        const auto name = entry.find(kind == "resource"            ? "uri"
                                     : kind == "resource template" ? "uriTemplate"
                                                                   : "name");
        skip(kind, name != entry.end() && name->is_string() ? name->get_ref<const std::string&>() : "",
             "larger than limits.max_entry_bytes");
        return false;
    }
    return true;
}

void CatalogBuilder::add_tool(const nlohmann::json& entry) {
    if (!admit_entry(entry, "tool")) {
        return;
    }
    ToolEntry tool_entry;
    try {
        tool_entry.tool = entry.get<mcp::Tool>();
    } catch (const std::exception&) {
        skip("tool", "", "malformed entry");
        return;
    }
    auto listed = join_name(upstream_, tool_entry.tool.name, NameRule::eTool);
    if (!listed) {
        skip("tool", tool_entry.tool.name, "name cannot be listed");
        return;
    }
    if (!tool_entry.tool.inputSchema.is_object()) {
        skip("tool", tool_entry.tool.name, "input schema is not an object");
        return;
    }
    if (listed_.contains("tool:" + *listed)) {
        skip("tool", tool_entry.tool.name, "listed twice");
        return;
    }
    count_item();
    listed_.insert("tool:" + *listed);
    tool_entry.original_name = std::move(tool_entry.tool.name);
    tool_entry.tool.name = std::move(*listed);
    tool_entry.tool.outputSchema.reset();
    strip_header_annotations(tool_entry.tool.inputSchema);
    trim(tool_entry.tool.description);
    catalog_.tools.push_back(std::move(tool_entry));
}

void CatalogBuilder::add_prompt(const nlohmann::json& entry) {
    if (!admit_entry(entry, "prompt")) {
        return;
    }
    PromptEntry prompt_entry;
    try {
        prompt_entry.prompt = entry.get<mcp::Prompt>();
    } catch (const std::exception&) {
        skip("prompt", "", "malformed entry");
        return;
    }
    auto listed = join_name(upstream_, prompt_entry.prompt.name, NameRule::ePrompt);
    if (!listed) {
        skip("prompt", prompt_entry.prompt.name, "name cannot be listed");
        return;
    }
    if (listed_.contains("prompt:" + *listed)) {
        skip("prompt", prompt_entry.prompt.name, "listed twice");
        return;
    }
    count_item();
    listed_.insert("prompt:" + *listed);
    prompt_entry.original_name = std::move(prompt_entry.prompt.name);
    prompt_entry.prompt.name = std::move(*listed);
    trim(prompt_entry.prompt.description);
    catalog_.prompts.push_back(std::move(prompt_entry));
}

void CatalogBuilder::add_resource(const nlohmann::json& entry) {
    if (!admit_entry(entry, "resource")) {
        return;
    }
    ResourceEntry resource_entry;
    try {
        resource_entry.resource = entry.get<mcp::Resource>();
    } catch (const std::exception&) {
        skip("resource", "", "malformed entry");
        return;
    }
    if (resource_entry.resource.uri.empty()) {
        skip("resource", "", "empty URI");
        return;
    }
    std::string listed = encode_resource_uri(upstream_, resource_entry.resource.uri);
    if (listed_.contains("resource:" + listed)) {
        skip("resource", resource_entry.resource.uri, "listed twice");
        return;
    }
    count_item();
    listed_.insert("resource:" + listed);
    resource_entry.original_uri = std::move(resource_entry.resource.uri);
    resource_entry.resource.uri = std::move(listed);
    trim(resource_entry.resource.description);
    catalog_.resources.push_back(std::move(resource_entry));
}

void CatalogBuilder::add_resource_template(const nlohmann::json& entry) {
    if (!admit_entry(entry, "resource template")) {
        return;
    }
    ResourceTemplateEntry template_entry;
    try {
        template_entry.resource_template = entry.get<mcp::ResourceTemplate>();
    } catch (const std::exception&) {
        skip("resource template", "", "malformed entry");
        return;
    }
    auto& listed_template = template_entry.resource_template;
    if (listed_template.uriTemplate.empty()) {
        skip("resource template", "", "empty URI template");
        return;
    }
    std::string listed = encode_resource_uri(upstream_, listed_template.uriTemplate);
    if (listed_.contains("template:" + listed)) {
        skip("resource template", listed_template.uriTemplate, "listed twice");
        return;
    }
    count_item();
    listed_.insert("template:" + listed);
    template_entry.original_template = std::move(listed_template.uriTemplate);
    listed_template.uriTemplate = std::move(listed);
    trim(listed_template.description);
    catalog_.templates.push_back(std::move(template_entry));
}

}  // namespace junction
