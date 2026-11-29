#pragma once

#include "fixture_server.hpp"
#include "gateway_runner.hpp"
#include "scripted_upstream.hpp"

#include <mcp/client/client.hpp>
#include <mcp/client/sync_client.hpp>

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace junction::test {

/// An upstream entry that launches the stdio fixture with @p args.
nlohmann::json stdio_upstream(const std::vector<std::string>& args = {},
                              const std::string& protocol = "auto",
                              const nlohmann::json& extra = nlohmann::json::object());

/// An upstream entry for the HTTP server at @p url.
nlohmann::json http_upstream(const std::string& url, const std::string& protocol = "auto",
                             const nlohmann::json& extra = nlohmann::json::object());

/// The admin listener's /metrics text.
std::string metrics_text(GatewayRunner& runner);

/// The value of the sample `name{labels}` in @p text, if it is there.
std::optional<double> metric_value(const std::string& text, const std::string& sample);

/// Whether connecting a 2026-07-28 client to @p url with @p setup fails.
bool connect_fails(const std::string& url, const ClientSetup& setup);

/// Every listed tool name, page by page.
std::vector<std::string> all_tool_names(mcp::Client& client, std::size_t* pages = nullptr);

/// Calls @p name and returns the result, or the error's message prefixed with "error: ".
struct CallOutcome {
    bool threw = false;
    int code = 0;
    bool is_error = false;
    std::string text;
};
CallOutcome call_tool(mcp::Client& client, const std::string& name,
                      const nlohmann::json& arguments = nlohmann::json::object());

/// A 2026-07-28 request body for @p method with @p params.
nlohmann::json modern_request(int id, const std::string& method,
                              nlohmann::json params = nlohmann::json::object());

/// The headers a 2026-07-28 client sends with @p body.
std::vector<std::pair<std::string, std::string>> modern_headers(const nlohmann::json& body);

/// A loopback port nothing listens on now.
std::uint16_t free_port();

/// Lines of the file at @p path.
std::size_t count_lines(const std::string& path);

}  // namespace junction::test
