#include "test_helpers.hpp"

#include <mcp/client/endpoint.hpp>
#include <mcp/client/error.hpp>
#include <mcp/transport/stdio_client.hpp>

#include <gtest/gtest.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace junction::test {
namespace {

/// The gateway binary, run as its own process with a configuration file.
class BinaryGateway {
   public:
    explicit BinaryGateway(nlohmann::json config) : dir_(test_dir()) {
        public_port_ = free_port();
        admin_port_ = free_port();
        config["listen"]["port"] = public_port_;
        config["admin"]["port"] = admin_port_;
        config["log_level"] = "info";
        config_path_ = dir_ + "/gateway.json";
        rewrite_config(config);
        log_path_ = dir_ + "/gateway.log";
        const std::string binary = JUNCTION_BINARY;
        std::vector<std::string> args = {binary, "--config", config_path_};
        std::vector<char*> argv;
        for (auto& arg : args) {
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
        const int log = ::open(log_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        pid_ = ::fork();
        if (pid_ == 0) {
            ::dup2(log, STDERR_FILENO);
            const int null = ::open("/dev/null", O_RDWR);
            ::dup2(null, STDIN_FILENO);
            ::dup2(null, STDOUT_FILENO);
            ::execv(argv[0], argv.data());
            ::_exit(127);
        }
        ::close(log);
        const bool ready = GatewayRunner::wait_for(
            [this] {
                if (exited()) {
                    return true;
                }
                try {
                    return http_request(admin_port_, "GET", "/readyz").status == 200;
                } catch (const std::exception&) {
                    return false;
                }
            },
            std::chrono::seconds(30));
        if (!ready || exited()) {
            throw std::runtime_error("the gateway binary did not become ready:\n" + log_text());
        }
    }

    ~BinaryGateway() {
        if (running_) {
            ::kill(pid_, SIGKILL);
            int status = 0;
            ::waitpid(pid_, &status, 0);
        }
    }

    BinaryGateway(const BinaryGateway&) = delete;
    BinaryGateway& operator=(const BinaryGateway&) = delete;

    [[nodiscard]] std::string url() const {
        return "http://127.0.0.1:" + std::to_string(public_port_) + "/mcp";
    }
    [[nodiscard]] std::uint16_t port() const { return public_port_; }
    [[nodiscard]] std::uint16_t admin_port() const { return admin_port_; }
    [[nodiscard]] pid_t pid() const { return pid_; }
    /// The configuration in the file, with the ports the gateway listens on.
    [[nodiscard]] const nlohmann::json& config() const { return config_; }

    /// Writes @p config to the gateway's configuration file, which it reads again on SIGHUP.
    void rewrite_config(const nlohmann::json& config) {
        config_ = config;
        std::ofstream(config_path_) << config.dump(2);
        ::chmod(config_path_.c_str(), 0600);
    }

    [[nodiscard]] std::string log_text() const {
        std::ifstream in(log_path_);
        std::ostringstream text;
        text << in.rdbuf();
        return text.str();
    }

    /// Sends SIGTERM and waits up to @p limit for the exit; returns the exit status, or -1 when the
    /// process did not exit in time.
    int terminate(std::chrono::seconds limit, std::chrono::milliseconds* took = nullptr) {
        const auto started = std::chrono::steady_clock::now();
        ::kill(pid_, SIGTERM);
        int status = -1;
        GatewayRunner::wait_for([this, &status] { return reap(&status); }, limit);
        if (took != nullptr) {
            *took = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
        }
        if (running_) {
            return -1;
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }

    [[nodiscard]] bool exited() {
        int status = 0;
        return reap(&status);
    }

#if defined(__linux__)
    [[nodiscard]] std::size_t status_bytes(const std::string& field) const {
        std::ifstream status("/proc/" + std::to_string(pid_) + "/status");
        std::string line;
        while (std::getline(status, line)) {
            if (line.rfind(field + ":", 0) == 0) {
                return std::stoull(line.substr(field.size() + 1)) * 1024;
            }
        }
        return 0;
    }
    /// Starts counting the peak resident memory again from now.
    void reset_peak() const { std::ofstream("/proc/" + std::to_string(pid_) + "/clear_refs") << "5"; }
#endif

   private:
    bool reap(int* status) {
        if (!running_) {
            return true;
        }
        if (::waitpid(pid_, status, WNOHANG) == pid_) {
            running_ = false;
        }
        return !running_;
    }

    std::string dir_;
    std::string config_path_;
    nlohmann::json config_;
    std::string log_path_;
    std::uint16_t public_port_ = 0;
    std::uint16_t admin_port_ = 0;
    pid_t pid_ = -1;
    bool running_ = true;
};

bool process_alive(pid_t pid) {
    if (::kill(pid, 0) != 0) {
        return errno != ESRCH;
    }
#if defined(__linux__)
    // A process that ended and waits to be reaped is not running.
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string text((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const auto close = text.rfind(')');
    if (close != std::string::npos && close + 2 < text.size() && text[close + 2] == 'Z') {
        return false;
    }
#endif
    return true;
}

TEST(GatewayEras, ClientInEachEraListsAndCallsThroughBinary) {
    BinaryGateway gateway(test_config({{"local", stdio_upstream({}, "auto")}}));
    mcp::Client direct(mcp::Endpoint::stdio({fixture_program()}));
    direct.sync().connect("junction-test", "1.0");
    const auto direct_names = all_tool_names(direct);
    const auto direct_echo =
        first_text(direct.sync().call_tool("echo", nlohmann::json{{"text", "through"}}));
    for (const bool modern : {true, false}) {
        auto client = connect_client(gateway.url(), modern);
        const auto names = all_tool_names(*client);
        ASSERT_EQ(names.size(), direct_names.size()) << "modern=" << modern;
        std::set<std::string> expected;
        for (const auto& name : direct_names) {
            expected.insert("local__" + name);
        }
        EXPECT_EQ(std::set<std::string>(names.begin(), names.end()), expected);
        EXPECT_EQ(call_tool(*client, "local__echo", {{"text", "through"}}).text, direct_echo);
    }
    EXPECT_EQ(gateway.terminate(std::chrono::seconds(25)), 0) << gateway.log_text();
}

TEST(MirroredHeaders, CurlLevelChecksOnTheRunningBinary) {
    HttpFixture upstream;
    BinaryGateway gateway(test_config({{"web", http_upstream(upstream.url(), "modern")}}));
    const auto body =
        modern_request(1, "tools/call", {{"name", "web__echo"}, {"arguments", {{"text", "wire"}}}});
    const auto valid = http_request(gateway.port(), "POST", "/mcp", modern_headers(body), body.dump());
    ASSERT_EQ(valid.status, 200U) << valid.body;
    EXPECT_NE(valid.body.find("wire"), std::string::npos);

    auto wrong_name = modern_headers(body);
    for (auto& [name, value] : wrong_name) {
        if (name == "Mcp-Name") {
            value = "web__blob";
        }
    }
    const auto name_mismatch = http_request(gateway.port(), "POST", "/mcp", wrong_name, body.dump());
    EXPECT_EQ(name_mismatch.status, 400U);
    EXPECT_NE(name_mismatch.body.find("-32020"), std::string::npos) << name_mismatch.body;

    auto wrong_method = modern_headers(body);
    for (auto& [name, value] : wrong_method) {
        if (name == "Mcp-Method") {
            value = "tools/list";
        }
    }
    EXPECT_EQ(http_request(gateway.port(), "POST", "/mcp", wrong_method, body.dump()).status, 400U);
    EXPECT_EQ(upstream.state().echoes.load(), 1U) << "a refused request reached the upstream";

    // The gateway lists tools without header annotations, so a call needs no Mcp-Param header.
    const auto annotated = modern_request(
        2, "tools/call", {{"name", "web__annotated"}, {"arguments", {{"region", "eu"}}}});
    const auto plain =
        http_request(gateway.port(), "POST", "/mcp", modern_headers(annotated), annotated.dump());
    EXPECT_EQ(plain.status, 200U) << plain.body;
    EXPECT_NE(plain.body.find("region=eu"), std::string::npos) << plain.body;
}

TEST(Shutdown, DrainsExitsAndLeavesNoChild) {
    HttpFixture upstream;
    const auto pids = test_dir() + "/pids";
    std::filesystem::remove(pids);
    auto config = test_config({{"web", http_upstream(upstream.url(), "modern")},
                               {"local", stdio_upstream({"--pid-file", pids}, "legacy")}});
    // The shipped shutdown times: drain 10 s, upstream close 5 s, hard stop 20 s.
    config["limits"].erase("drain_timeout_ms");
    config["limits"].erase("upstream_close_timeout_ms");
    config["limits"].erase("shutdown_timeout_ms");
    BinaryGateway gateway(config);
    ASSERT_EQ(count_lines(pids), 1U);
    pid_t child = 0;
    std::ifstream(pids) >> child;
    ASSERT_TRUE(process_alive(child));

    auto slow_client = connect_client(gateway.url(), true);
    auto in_flight = std::async(std::launch::async,
                                [&] { return call_tool(*slow_client, "web__slow", {{"ms", 3000}}); });
    ASSERT_TRUE(GatewayRunner::wait_for([&] { return upstream.state().slow_started.load() == 1; }));
    auto late_client = connect_client(gateway.url(), true);

    std::chrono::milliseconds took{0};
    auto exit_status = std::async(std::launch::async,
                                  [&] { return gateway.terminate(std::chrono::seconds(25), &took); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto late = call_tool(*late_client, "web__echo", {{"text", "late"}});
    EXPECT_TRUE(late.threw || late.is_error) << "a call after SIGTERM was served: " << late.text;
    EXPECT_EQ(upstream.state().echoes.load(), 0U);

    const auto drained = in_flight.get();
    EXPECT_FALSE(drained.is_error || drained.threw) << drained.text;
    EXPECT_EQ(drained.text, "done");
    EXPECT_EQ(exit_status.get(), 0) << gateway.log_text();
    EXPECT_LT(took, std::chrono::seconds(25));
    EXPECT_TRUE(GatewayRunner::wait_for([&] { return !process_alive(child); }, std::chrono::seconds(5)))
        << "the launched server outlived the gateway";
    EXPECT_NE(gateway.log_text().find("gateway_stopped"), std::string::npos);
}

#if defined(__linux__)
TEST(OversizeResultHttp, IsRefusedWithBoundedMemory) {
    HttpFixture upstream;
    auto config =
        test_config({{"web", http_upstream(upstream.url(), "modern", {{"max_inflight", 105}})}});
    config["limits"]["max_inflight_calls"] = 105;
    BinaryGateway gateway(config);
    constexpr double g_MIB_D = 1024.0 * 1024.0;
    auto client = connect_client(gateway.url(), true);
    ASSERT_EQ(call_tool(*client, "web__blob", {{"bytes", 1000}}).text.size(), 1000U);

    const auto growth_of = [&gateway](const std::function<void()>& work) {
        const auto before = gateway.status_bytes("VmRSS");
        gateway.reset_peak();
        work();
        const auto peak = gateway.status_bytes("VmHWM");
        return peak > before ? static_cast<double>(peak - before) : 0.0;
    };

    const double single = growth_of([&] {
        for (const std::size_t bytes : {5 * 1024 * 1024, 20 * 1024 * 1024}) {
            const auto outcome = call_tool(*client, "web__blob", {{"bytes", bytes}});
            EXPECT_TRUE(outcome.is_error);
            EXPECT_EQ(outcome.text.rfind("upstream result too large", 0), 0U) << outcome.text;
        }
    });
#if JUNCTION_MEMORY_BOUNDS
    EXPECT_LT(single, 80 * g_MIB_D);
#endif

    const auto concurrent = [&](std::size_t calls, std::size_t bytes, bool succeed) {
        std::vector<std::future<CallOutcome>> results;
        for (std::size_t i = 0; i < calls; ++i) {
            results.push_back(std::async(std::launch::async, [&gateway, bytes] {
                auto own = connect_client(gateway.url(), true);
                return call_tool(*own, "web__blob", {{"bytes", bytes}});
            }));
        }
        for (auto& result : results) {
            const auto outcome = result.get();
            if (succeed) {
                EXPECT_FALSE(outcome.is_error || outcome.threw) << outcome.text.substr(0, 200);
            } else {
                EXPECT_EQ(outcome.text.rfind("upstream result too large", 0), 0U)
                    << outcome.text.substr(0, 200);
            }
        }
    };
    const double eight = growth_of([&] { concurrent(8, 16 * 1024 * 1024, false); });
    const double at_cap = growth_of([&] { concurrent(105, 4 * 1024 * 1024 - 1024, true); });
#if JUNCTION_MEMORY_BOUNDS
    EXPECT_LT(eight, (8 * 3 * 4.0625 + 80) * g_MIB_D);
    EXPECT_LT(at_cap, (105 * 3 * 4.0625 + 80) * g_MIB_D);
#endif
    EXPECT_EQ(gateway.terminate(std::chrono::seconds(25)), 0);
}

TEST(MalformedResults, NeverCrashAndNeverSucceed) {
    const std::size_t numbers = 100000;
    std::string numbers_body;
    ScriptedUpstream upstream(
        [&numbers_body, numbers](const nlohmann::json& message) -> std::optional<ScriptedReply> {
            if (message.value("method", "") != "tools/call") {
                return std::nullopt;
            }
            const std::string name = message["params"]["name"];
            if (name == "wrongtype") {
                return ScriptedUpstream::result(message, {{"content", "not a list"}});
            }
            if (name == "missing") {
                return ScriptedUpstream::result(message, {{"isError", false}});
            }
            if (name == "numbers") {
                nlohmann::json content = nlohmann::json::array();
                for (std::size_t i = 0; i < numbers; ++i) {
                    content.push_back(i);
                }
                auto reply = ScriptedUpstream::result(message, {{"content", std::move(content)}});
                numbers_body = reply.body;
                return reply;
            }
            if (name == "notobject") {
                return ScriptedUpstream::result(message, "a string");
            }
            if (name == "wrongid") {
                nlohmann::json other = message;
                other["id"] = 987654321;
                return ScriptedUpstream::result(other, {{"content", nlohmann::json::array()}});
            }
            if (name == "garbage") {
                ScriptedReply reply;
                reply.body = "{\"jsonrpc\":\"2.0\",\"id\":";
                return reply;
            }
            return std::nullopt;
        });
    nlohmann::json tools = nlohmann::json::array();
    for (const char* name :
         {"wrongtype", "missing", "numbers", "notobject", "wrongid", "garbage", "echo"}) {
        tools.push_back({{"name", name}, {"inputSchema", {{"type", "object"}}}});
    }
    upstream.set_tools(tools);
    auto config = test_config({{"bad", http_upstream(upstream.url(), "modern")}});
    config["limits"]["call_timeout_ms"] = 1000;
    BinaryGateway gateway(config);
    auto client = connect_client(gateway.url(), true);
    for (const char* name : {"wrongtype", "missing", "notobject", "wrongid", "garbage"}) {
        const auto outcome = call_tool(*client, std::string("bad__") + name);
        EXPECT_TRUE(outcome.threw || outcome.is_error) << name << " reached the client as a success";
    }
    const auto before = gateway.status_bytes("VmRSS");
    gateway.reset_peak();
    const auto outcome = call_tool(*client, "bad__numbers");
    EXPECT_TRUE(outcome.threw || outcome.is_error);
    const auto peak = gateway.status_bytes("VmHWM");
    ASSERT_FALSE(numbers_body.empty());
#if JUNCTION_MEMORY_BOUNDS
    // The tree a JSON parse builds of many small values takes several times their text, and the
    // read buffers and the tree's growth can overlap, so the peak varies from run to run between
    // about 5 and 12 times the text.
    EXPECT_LT(peak > before ? peak - before : 0, 16 * numbers_body.size());
#endif
    EXPECT_FALSE(gateway.exited()) << gateway.log_text();
    EXPECT_EQ(gateway.terminate(std::chrono::seconds(25)), 0);
}
#endif

TEST(ConfigReload, SighupRereadsTheFileOfTheRunningBinary) {
    BinaryGateway gateway(test_config({{"local", stdio_upstream({}, "legacy")}}));
    auto client = connect_client(gateway.url(), true);
    const auto reloads = [&gateway](const std::string& result) {
        return metric_value(http_request(gateway.admin_port(), "GET", "/metrics").body,
                            "junction_config_reloads_total{result=\"" + result + "\"}")
            .value_or(-1);
    };
    auto next = gateway.config();
    next["limits"]["call_timeout_ms"] = 250;
    gateway.rewrite_config(next);
    ASSERT_EQ(::kill(gateway.pid(), SIGHUP), 0);
    ASSERT_TRUE(GatewayRunner::wait_for([&] { return reloads("applied") == 1; })) << gateway.log_text();
    EXPECT_EQ(call_tool(*client, "local__slow", {{"ms", 2000}}).text,
              "upstream timed out: no answer within 250 ms");

    next["listen"]["port"] = free_port();
    gateway.rewrite_config(next);
    ASSERT_EQ(::kill(gateway.pid(), SIGHUP), 0);
    ASSERT_TRUE(GatewayRunner::wait_for([&] { return reloads("refused") == 1; })) << gateway.log_text();
    EXPECT_NE(gateway.log_text().find(R"("restart_required":["listen.port"])"), std::string::npos)
        << gateway.log_text();
    EXPECT_EQ(call_tool(*client, "local__echo", {{"text", "still"}}).text, "still");
    client.reset();
    EXPECT_EQ(gateway.terminate(std::chrono::seconds(25)), 0);
}

TEST(StdioClients, ServedOverStandardInputAndOutput) {
    HttpFixture upstream;
    const std::string dir = test_dir() + "/stdio-gateway";
    std::filesystem::create_directories(dir);
    nlohmann::json config = test_config(
        {{"web", http_upstream(upstream.url(), "modern")}, {"local", stdio_upstream({}, "legacy")}});
    config["admin"] = {{"enabled", false}};
    const std::string config_path = dir + "/gateway.json";
    std::ofstream(config_path) << config.dump(2);
    ::chmod(config_path.c_str(), 0600);

    std::promise<mcp::ProcessExit> exited;
    auto exit_status = exited.get_future();
    mcp::StdioProcessOptions process;
    process.command = JUNCTION_BINARY;
    process.arguments = {"--config", config_path, "--stdio"};
    process.stderr_mode = mcp::StderrMode::eCapture;
    std::mutex log_mutex;
    std::string log;
    process.on_stderr_line = [&](std::string_view line) {
        std::scoped_lock lock(log_mutex);
        log.append(line).append("\n");
    };
    process.on_exit = [&exited](const mcp::ProcessExit& exit) { exited.set_value(exit); };
    mcp::StdioRestartPolicy no_restart;
    no_restart.max_restarts = 0;
    {
        mcp::Client client(mcp::Endpoint::stdio(process, no_restart), client_options(false));
        client.sync().connect("junction-test", "1.0");
        const auto names = all_tool_names(client);
        const std::set<std::string> listed(names.begin(), names.end());
        EXPECT_TRUE(listed.contains("web__echo"));
        EXPECT_TRUE(listed.contains("local__echo"));
        EXPECT_EQ(call_tool(client, "web__echo", {{"text", "over stdio"}}).text, "over stdio");
        EXPECT_EQ(call_tool(client, "local__echo", {{"text", "both ways"}}).text, "both ways");
        // Closing the client ends the gateway's input, which ends the gateway.
        client.close();
    }
    ASSERT_EQ(exit_status.wait_for(std::chrono::seconds(30)), std::future_status::ready);
    const auto status = exit_status.get();
    std::scoped_lock lock(log_mutex);
    EXPECT_FALSE(status.signaled) << log;
    EXPECT_EQ(status.code, 0) << log;
    EXPECT_NE(log.find("\"gateway_stopped\""), std::string::npos) << log;
    EXPECT_EQ(log.find("\"error\""), std::string::npos) << log;
}

TEST(StdioClients, StopsOnSigtermWithoutAnInputEnd) {
    HttpFixture upstream;
    const std::string dir = test_dir() + "/stdio-sigterm";
    std::filesystem::create_directories(dir);
    nlohmann::json config = test_config({{"web", http_upstream(upstream.url(), "modern")}});
    config["admin"] = {{"enabled", false}};
    const std::string config_path = dir + "/gateway.json";
    std::ofstream(config_path) << config.dump(2);
    ::chmod(config_path.c_str(), 0600);
    // Standard input stays open: a pipe nobody writes to.
    int input[2];
    ASSERT_EQ(::pipe(input), 0);
    const std::string log_path = dir + "/gateway.log";
    // Emptied before the child starts, so the wait below reads this run's lines only.
    const int log = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ASSERT_GE(log, 0);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(input[0], STDIN_FILENO);
        ::dup2(log, STDERR_FILENO);
        const int null = ::open("/dev/null", O_WRONLY);
        ::dup2(null, STDOUT_FILENO);
        ::close(input[1]);
        ::execl(JUNCTION_BINARY, JUNCTION_BINARY, "--config", config_path.c_str(), "--stdio",
                static_cast<char*>(nullptr));
        ::_exit(127);
    }
    ::close(input[0]);
    ::close(log);
    // A failed assertion returns early: the child still ends with the test.
    struct Reap {
        pid_t pid;
        bool done = false;
        ~Reap() {
            if (!done) {
                ::kill(pid, SIGKILL);
                int ignored = 0;
                ::waitpid(pid, &ignored, 0);
            }
        }
    } reap{pid};
    const auto read_log = [&log_path] {
        std::ifstream in(log_path);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    ASSERT_TRUE(GatewayRunner::wait_for(
        [&] { return read_log().find("\"gateway_ready\"") != std::string::npos; },
        std::chrono::seconds(30)))
        << read_log();
    const auto signalled = std::chrono::steady_clock::now();
    ::kill(pid, SIGTERM);
    int status = 0;
    ASSERT_TRUE(GatewayRunner::wait_for([&] { return ::waitpid(pid, &status, WNOHANG) == pid; },
                                        std::chrono::seconds(30)))
        << read_log();
    reap.done = true;
    ::close(input[1]);
    EXPECT_TRUE(WIFEXITED(status)) << read_log();
    EXPECT_EQ(WEXITSTATUS(status), 0) << read_log();
    EXPECT_LT(std::chrono::steady_clock::now() - signalled, std::chrono::seconds(10)) << read_log();
    EXPECT_NE(read_log().find("\"gateway_stopped\""), std::string::npos) << read_log();
}

}  // namespace
}  // namespace junction::test
