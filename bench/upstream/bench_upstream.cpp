// The MCP server the benchmark puts behind every gateway.
//
//   junction-bench-upstream --port PORT [--servers N] [--tools T] [--threads K]
//       N servers over Streamable HTTP on 127.0.0.1, server i on port PORT + i
//   junction-bench-upstream --stdio [--index I] [--tools T]
//       server I over standard input and output
//
// Server 0 has the tools echo {text}, which returns the text, and blob {bytes}, which returns a
// text of that many bytes. Every server i also has T tools named sII_tJJJ that answer as echo
// does. The names differ between servers, so a gateway that does not prefix names serves them
// all. Every server speaks revision 2026-07-28 and the earlier revisions.

#include <mcp/core/async.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/http_session_manager.hpp>

#include <boost/asio.hpp>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace asio = boost::asio;

namespace {

constexpr int g_MAX_SERVERS = 64;
constexpr int g_MAX_TOOLS = 10000;
constexpr int g_MAX_THREADS = 64;
/// Events each session keeps for a client that resumes a stream. The SDK's default of 1,024, up to
/// 32 MiB per session, outgrows the upstream's memory when many sessions each receive the pages
/// of a long tool list.
constexpr std::size_t g_EVENTS_PER_SESSION = 16;

nlohmann::json text_result(const std::string& text) {
    return nlohmann::json{{"content", nlohmann::json::array({{{"type", "text"}, {"text", text}}})},
                          {"isError", false}};
}

// One shared text per size, so the server's own cost does not grow with the size asked for.
std::shared_ptr<const std::string> blob_of(std::size_t bytes) {
    static std::mutex mutex;
    static std::map<std::size_t, std::shared_ptr<const std::string>> cache;
    const std::lock_guard lock(mutex);
    auto& slot = cache[bytes];
    if (!slot) {
        slot = std::make_shared<const std::string>(bytes, 'x');
    }
    return slot;
}

mcp::Tool make_tool(const std::string& name, const std::string& description, nlohmann::json schema) {
    mcp::Tool tool;
    tool.name = name;
    tool.description = description;
    tool.inputSchema = std::move(schema);
    return tool;
}

mcp::Task<nlohmann::json> echo(mcp::Context& /*context*/, const nlohmann::json& args) {
    co_return text_result(args.value("text", std::string{}));
}

mcp::Task<nlohmann::json> blob(mcp::Context& /*context*/, const nlohmann::json& args) {
    const auto text = blob_of(args.value("bytes", std::size_t{0}));
    co_return text_result(*text);
}

std::unique_ptr<mcp::Server> make_server(int index, int tools) {
    mcp::ServerCapabilities capabilities;
    capabilities.tools = mcp::ServerCapabilities::ToolsCapability{};
    mcp::Implementation info;
    info.name = "bench-upstream";
    info.version = "1.0.0";
    auto server = std::make_unique<mcp::Server>(info, capabilities);
    mcp::ToolValidationOptions validation;
    validation.validate_arguments = false;
    validation.validate_structured_content = false;
    server->set_tool_validation(validation);

    const nlohmann::json text_schema = {{"type", "object"},
                                        {"properties", {{"text", {{"type", "string"}}}}},
                                        {"required", nlohmann::json::array({"text"})}};
    if (index == 0) {
        server->add_raw_tool(make_tool("echo", "Returns the text it is given.", text_schema), echo);
        const nlohmann::json bytes_schema = {
            {"type", "object"},
            {"properties", {{"bytes", {{"type", "integer"}, {"minimum", 0}}}}},
            {"required", nlohmann::json::array({"bytes"})}};
        server->add_raw_tool(
            make_tool("blob", "Returns a text of the number of bytes it is given.", bytes_schema),
            blob);
    }
    for (int i = 0; i < tools; ++i) {
        char name[32];
        std::snprintf(name, sizeof name, "s%02d_t%03d", index, i);
        const std::string description = std::string("Returns the text it is given. Catalog entry ") +
                                        name + ", one of many that give the listing a realistic size.";
        server->add_raw_tool(make_tool(name, description, text_schema), echo);
    }
    return server;
}

int parse_int(std::string_view flag, const std::string& value, int low, int high) {
    try {
        std::size_t used = 0;
        const int parsed = std::stoi(value, &used);
        if (used == value.size() && parsed >= low && parsed <= high) {
            return parsed;
        }
    } catch (const std::exception&) {
    }
    std::cerr << flag << " takes a number from " << low << " to " << high << "\n";
    std::exit(2);
}

}  // namespace

int main(int argc, char** argv) {
    int port = -1;
    int servers = 1;
    int tools = 0;
    int threads = 2;
    int index = 0;
    bool stdio = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << arg << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--port") {
            port = parse_int(arg, next(), 1, 65535);
        } else if (arg == "--servers") {
            servers = parse_int(arg, next(), 1, g_MAX_SERVERS);
        } else if (arg == "--tools") {
            tools = parse_int(arg, next(), 0, g_MAX_TOOLS);
        } else if (arg == "--threads") {
            threads = parse_int(arg, next(), 1, g_MAX_THREADS);
        } else if (arg == "--index") {
            index = parse_int(arg, next(), 0, g_MAX_SERVERS - 1);
        } else if (arg == "--stdio") {
            stdio = true;
        } else {
            std::cerr << "unknown argument " << arg << "\n";
            return 2;
        }
    }
    if (stdio == (port >= 0)) {
        std::cerr << "give either --stdio or --port\n";
        return 2;
    }
    if (stdio) {
        make_server(index, tools)->run_stdio();
        return 0;
    }
    if (port + servers - 1 > 65535) {
        std::cerr << "--port plus --servers runs past port 65535\n";
        return 2;
    }

    asio::io_context io;
    std::vector<std::unique_ptr<mcp::Server>> hosted;
    std::vector<std::unique_ptr<mcp::StreamableHttpSessionManager>> managers;
    for (int i = 0; i < servers; ++i) {
        hosted.push_back(make_server(i, tools));
        managers.push_back(std::make_unique<mcp::StreamableHttpSessionManager>(
            io.get_executor(), "127.0.0.1", static_cast<unsigned short>(port + i), *hosted.back(),
            g_EVENTS_PER_SESSION));
        asio::co_spawn(io, managers.back()->listen(), asio::detached);
    }
    asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](const boost::system::error_code& /*error*/, int /*signal*/) {
        for (auto& manager : managers) {
            manager->close();
        }
        io.stop();
    });
    std::cerr << "listening on 127.0.0.1:" << port << " servers=" << servers << " tools=" << tools
              << std::endl;
    std::vector<std::thread> pool;
    for (int i = 1; i < threads; ++i) {
        pool.emplace_back([&io] { io.run(); });
    }
    io.run();
    for (auto& thread : pool) {
        thread.join();
    }
    managers.clear();
    return 0;
}
