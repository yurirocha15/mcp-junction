#include "gateway_runner.hpp"

#include <mcp/client/endpoint.hpp>
#include <mcp/client/sync_client.hpp>
#include <mcp/transport/http_client.hpp>
#include <mcp/transport/tls.hpp>

#include <gtest/gtest.h>

#include <filesystem>
#include <stdexcept>

namespace junction::test {

const char* fixture_program() { return JUNCTION_FIXTURE_PROGRAM; }

std::string test_dir() {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    std::filesystem::path dir = std::filesystem::path(JUNCTION_TEST_DIR) / "work";
    if (info != nullptr) {
        dir /= std::string(info->test_suite_name()) + "." + info->name();
    }
    std::filesystem::create_directories(dir);
    return dir.string();
}

nlohmann::json test_config(nlohmann::json upstreams, const nlohmann::json& overrides) {
    nlohmann::json config = {
        {"listen", {{"host", "127.0.0.1"}, {"port", 0}}},
        {"admin", {{"host", "127.0.0.1"}, {"port", 0}}},
        {"log_level", "debug"},
        {"limits",
         {{"restart_backoff_initial_ms", 50},
          {"restart_backoff_max_ms", 400},
          {"circuit_open_ms", 200},
          {"drain_timeout_ms", 2000},
          {"upstream_close_timeout_ms", 5000},
          {"shutdown_timeout_ms", 10000}}},
        {"upstreams", std::move(upstreams)},
    };
    config.merge_patch(overrides);
    return config;
}

GatewayRunner::GatewayRunner(const nlohmann::json& config, bool wait_ready, EnvLookup env) {
    Config parsed = parse_config(config, "test-config.json", env);
    redactor_ = std::make_shared<Redactor>();
    for (const auto& secret : parsed.secrets) {
        redactor_->add(secret);
    }
    logger_ = std::make_shared<Logger>(
        parse_log_level(parsed.log_level),
        [this](std::string_view line) {
            std::scoped_lock lock(mutex_);
            lines_.emplace_back(line);
        },
        redactor_);
    gateway_ = std::make_unique<Gateway>(std::move(parsed), logger_, std::move(env));
    thread_ = std::thread([this] {
        try {
            gateway_->run();
        } catch (...) {
            std::scoped_lock lock(mutex_);
            error_ = std::current_exception();
        }
        finished_ = true;
    });
    if (wait_ready) {
        const bool ready =
            wait_for([this] { return finished_ || (gateway_->ready() && gateway_->port() != 0); },
                     std::chrono::seconds(30));
        if (!ready || finished_) {
            const auto lines = logs();
            std::string tail;
            for (std::size_t i = lines.size() > 20 ? lines.size() - 20 : 0; i < lines.size(); ++i) {
                tail += lines[i] + "\n";
            }
            stop();
            throw std::runtime_error("the gateway did not become ready:\n" + tail);
        }
    } else {
        wait_for([this] { return finished_ || gateway_->admin_port() != 0; });
    }
}

GatewayRunner::~GatewayRunner() { stop(); }

std::string GatewayRunner::url() const {
    return "http://127.0.0.1:" + std::to_string(gateway_->port()) + "/mcp";
}

std::vector<std::string> GatewayRunner::logs() const {
    std::scoped_lock lock(mutex_);
    return lines_;
}

bool GatewayRunner::logged(const std::string& text) const {
    std::scoped_lock lock(mutex_);
    for (const auto& line : lines_) {
        if (line.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool GatewayRunner::wait_for(const std::function<bool()>& condition,
                             std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

void GatewayRunner::stop() {
    if (thread_.joinable()) {
        // stop() does nothing before run_http() runs: repeat it until run() has returned.
        while (!finished_) {
            gateway_->stop();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        thread_.join();
    }
}

std::exception_ptr GatewayRunner::error() const {
    std::scoped_lock lock(mutex_);
    return error_;
}

mcp::ClientOptions client_options(bool modern) {
    mcp::ClientOptions options;
    options.protocol =
        modern ? mcp::ClientProtocol::pinned("2026-07-28") : mcp::ClientProtocol::legacy();
    options.request_timeout = std::chrono::seconds(60);
    return options;
}

std::unique_ptr<mcp::Client> connect_client(const std::string& url, bool modern) {
    auto client = std::make_unique<mcp::Client>(mcp::Endpoint::http(url), client_options(modern));
    client->sync().connect("junction-test", "1.0");
    return client;
}

std::unique_ptr<mcp::Client> connect_client(const std::string& url, bool modern,
                                            const ClientSetup& setup) {
    mcp::HttpEndpointOptions http;
    http.configure = [setup](mcp::HttpClientTransport& transport) {
        if (!setup.ca_file.empty() || !setup.certificate_file.empty()) {
            mcp::TlsClientOptions tls;
            if (!setup.ca_file.empty()) {
                tls.use_system_roots = false;
                tls.ca_files = {setup.ca_file};
            }
            tls.client_certificate_file = setup.certificate_file;
            tls.client_key_file = setup.key_file;
            transport.set_tls(tls);
        }
        if (!setup.bearer_token.empty()) {
            transport.set_bearer_token_provider([token = setup.bearer_token] { return token; });
        }
    };
    auto client = std::make_unique<mcp::Client>(mcp::Endpoint::http(url, std::move(http)),
                                                client_options(modern));
    client->sync().connect("junction-test", "1.0");
    return client;
}

std::string first_text(const mcp::CallToolResult& result) {
    if (result.content.empty()) {
        return {};
    }
    const nlohmann::json item = result.content.front();
    return item.value("text", std::string());
}

}  // namespace junction::test
