// An upstream MCP server for the gateway's tests, served over standard input and output.
//
//   junction-fixture [--legacy-only | --modern-only] [--count-file FILE] [--extra-tools N]
//                    [--no-prompts] [--exit-at-start CODE] [--starts-file FILE]
//                    [--serve-first-only] [--pid-file FILE]
//
// --starts-file FILE  append a line to FILE at each start
// --serve-first-only  with --starts-file: exit with status 1 at once unless this is the first start
// --pid-file FILE     append the process id to FILE

#include "fixture_server.hpp"

#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

int main(int argc, char** argv) {
    junction::test::FixtureOptions options;
    std::string starts_file;
    std::string pid_file;
    bool serve_first_only = false;
    int exit_at_start = -1;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << arg << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--legacy-only") {
            options.modern = false;
        } else if (arg == "--modern-only") {
            options.legacy = false;
        } else if (arg == "--count-file") {
            options.count_file = next();
        } else if (arg == "--extra-tools") {
            options.extra_tools = std::stoul(next());
        } else if (arg == "--no-prompts") {
            options.prompts_and_resources = false;
        } else if (arg == "--exit-at-start") {
            exit_at_start = std::stoi(next());
        } else if (arg == "--starts-file") {
            starts_file = next();
        } else if (arg == "--serve-first-only") {
            serve_first_only = true;
        } else if (arg == "--pid-file") {
            pid_file = next();
        } else {
            std::cerr << "unknown argument " << arg << "\n";
            return 2;
        }
    }
    if (!pid_file.empty()) {
        std::ofstream(pid_file, std::ios::app) << ::getpid() << "\n";
    }
    if (!starts_file.empty()) {
        std::size_t starts = 0;
        {
            std::ifstream in(starts_file);
            std::string line;
            while (std::getline(in, line)) {
                ++starts;
            }
        }
        std::ofstream(starts_file, std::ios::app) << "start\n";
        if (serve_first_only && starts > 0) {
            return 1;
        }
    }
    if (exit_at_start >= 0) {
        return exit_at_start;
    }
    mcp::Server server("fixture", "1.0.0");
    junction::test::add_fixture_features(server, std::make_shared<junction::test::FixtureState>(),
                                         options);
    mcp::ServerProtocolPolicy policy;
    policy.serve_modern = options.modern;
    policy.serve_legacy = options.legacy;
    server.set_protocol_policy(policy);
    server.run_stdio();
    return 0;
}
