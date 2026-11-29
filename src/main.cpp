#include "config.hpp"
#include "gateway.hpp"
#include "log.hpp"
#include "tls.hpp"

#include <junction/version.hpp>

#if MCP_JUNCTION_MIMALLOC
#include <mimalloc.h>
#endif

#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace {

constexpr std::string_view g_USAGE =
    "Usage: mcp-junction --config FILE [--check | --stdio]\n"
    "       mcp-junction --version | --help\n"
    "\n"
    "Serves the tools, prompts and resources of the MCP servers FILE names on one\n"
    "Streamable HTTP endpoint, or to one client over standard input and output.\n"
    "\n"
    "  --config FILE  the JSON configuration\n"
    "  --check        read and check FILE, then exit: 0 when it is valid\n"
    "  --stdio        serve one client over standard input and output instead of HTTP\n"
    "  --version      print the version\n"
    "  --help         print this text\n"
    "\n"
    "On SIGHUP the gateway reads FILE again and applies the settings that can change\n"
    "while it serves: log_level, auth.tokens, the in-flight limits and call_timeout_ms.\n";

}  // namespace

int main(int argc, char** argv) {
#if MCP_JUNCTION_MIMALLOC
    // Memory the gateway frees goes back to the system at once, so its resident size follows what
    // it holds. MIMALLOC_PURGE_DELAY in the environment still takes precedence.
    mi_option_set_default(mi_option_purge_delay, 0);
#endif
    std::string config_path;
    bool check_only = false;
    bool stdio = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            std::cout << g_USAGE;
            return 0;
        }
        if (arg == "--version") {
            std::cout << "mcp-junction " << junction::g_VERSION << "\n";
            return 0;
        }
        if (arg == "--check") {
            check_only = true;
        } else if (arg == "--stdio") {
            stdio = true;
        } else if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else {
            std::cerr << "mcp-junction: unknown argument " << arg << "\n\n" << g_USAGE;
            return 2;
        }
    }
    if (config_path.empty()) {
        std::cerr << "mcp-junction: --config is required\n\n" << g_USAGE;
        return 2;
    }

    junction::Config config;
    try {
        config = junction::load_config_file(config_path);
        junction::check_tls(config);
    } catch (const std::exception& error) {
        std::cerr << "mcp-junction: " << error.what() << "\n";
        return 1;
    }
    if (check_only) {
        std::cout << "mcp-junction: " << config_path << " is valid (" << config.upstreams.size()
                  << " upstreams)\n";
        return 0;
    }

    auto redactor = std::make_shared<junction::Redactor>();
    for (const auto& secret : config.secrets) {
        redactor->add(secret);
    }
    auto logger = junction::Logger::to_stderr(junction::parse_log_level(config.log_level), redactor);
    try {
        junction::Gateway gateway(std::move(config), logger);
        gateway.set_config_file(config_path);
        if (stdio) {
            gateway.run_stdio();
        } else {
            gateway.run();
        }
    } catch (const std::exception& error) {
        logger->error("gateway_failed", {{"error", error.what()}});
        return 1;
    }
    return 0;
}
