#include "test_helpers.hpp"

#include <mcp/client/error.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <fstream>
#include <sstream>

namespace junction::test {

nlohmann::json stdio_upstream(const std::vector<std::string>& args, const std::string& protocol,
                              const nlohmann::json& extra) {
    nlohmann::json command = nlohmann::json::array();
    command.push_back(fixture_program());
    for (const auto& arg : args) {
        command.push_back(arg);
    }
    nlohmann::json upstream = {{"command", std::move(command)}, {"protocol", protocol}};
    upstream.merge_patch(extra);
    return upstream;
}

nlohmann::json http_upstream(const std::string& url, const std::string& protocol,
                             const nlohmann::json& extra) {
    nlohmann::json upstream = {{"url", url}, {"protocol", protocol}};
    upstream.merge_patch(extra);
    return upstream;
}

std::string metrics_text(GatewayRunner& runner) {
    return http_request(runner.admin_port(), "GET", "/metrics").body;
}

std::optional<double> metric_value(const std::string& text, const std::string& sample) {
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind(sample + " ", 0) == 0) {
            return std::stod(line.substr(sample.size() + 1));
        }
    }
    return std::nullopt;
}

bool connect_fails(const std::string& url, const ClientSetup& setup) {
    try {
        (void)connect_client(url, true, setup);
        return false;
    } catch (const std::exception&) {
        return true;
    }
}

std::vector<std::string> all_tool_names(mcp::Client& client, std::size_t* pages) {
    std::vector<std::string> names;
    std::optional<std::string> cursor;
    std::size_t count = 0;
    do {
        auto page = client.sync().list_tools(cursor);
        ++count;
        for (const auto& tool : page.tools) {
            names.push_back(tool.name);
        }
        cursor = page.nextCursor;
    } while (cursor);
    if (pages != nullptr) {
        *pages = count;
    }
    return names;
}

CallOutcome call_tool(mcp::Client& client, const std::string& name, const nlohmann::json& arguments) {
    CallOutcome outcome;
    try {
        const auto result = client.sync().call_tool(name, arguments);
        outcome.is_error = result.isError.value_or(false);
        outcome.text = first_text(result);
    } catch (const mcp::McpError& error) {
        outcome.threw = true;
        outcome.code = error.code();
        outcome.text = error.message();
    } catch (const std::exception& error) {
        outcome.threw = true;
        outcome.text = error.what();
    }
    return outcome;
}

nlohmann::json modern_request(int id, const std::string& method, nlohmann::json params) {
    params["_meta"] = {
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"io.modelcontextprotocol/clientCapabilities", nlohmann::json::object()},
        {"io.modelcontextprotocol/clientInfo", {{"name", "wire-test"}, {"version", "1"}}}};
    return {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}};
}

std::vector<std::pair<std::string, std::string>> modern_headers(const nlohmann::json& body) {
    std::vector<std::pair<std::string, std::string>> headers = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json, text/event-stream"},
        {"MCP-Protocol-Version", "2026-07-28"},
        {"Mcp-Method", body.at("method").get<std::string>()}};
    const auto method = body.at("method").get<std::string>();
    if (method == "tools/call" || method == "prompts/get") {
        headers.emplace_back("Mcp-Name", body.at("params").at("name").get<std::string>());
    }
    return headers;
}

std::uint16_t free_port() {
    boost::asio::io_context io;
    boost::asio::ip::tcp::acceptor acceptor(
        io, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
    return acceptor.local_endpoint().port();
}

std::size_t count_lines(const std::string& path) {
    std::ifstream in(path);
    std::size_t lines = 0;
    std::string line;
    while (std::getline(in, line)) {
        ++lines;
    }
    return lines;
}

}  // namespace junction::test
