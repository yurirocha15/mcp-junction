#include "test_helpers.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <thread>
#include <vector>

namespace junction::test {
namespace {

std::chrono::seconds stress_time() {
    const char* value = std::getenv("JUNCTION_STRESS_SECONDS");
    return std::chrono::seconds(value == nullptr ? 60 : std::atoi(value));
}

TEST(Concurrency, SessionsTimesUpstreamsUnderRestart) {
    HttpFixture remote;
    GatewayRunner runner(test_config({{"local", stdio_upstream({}, "legacy", {{"max_restarts", 1000}})},
                                      {"web", http_upstream(remote.url(), "modern")}},
                                     {{"log_level", "warn"}}));
    const auto until = std::chrono::steady_clock::now() + stress_time();
    std::atomic<std::uint64_t> answered{0};
    std::atomic<std::uint64_t> succeeded{0};
    std::atomic<std::uint64_t> unexpected{0};
    std::vector<std::thread> callers;
    for (int session = 0; session < 4; ++session) {
        callers.emplace_back([&, session] {
            auto client = connect_client(runner.url(), session % 2 == 0);
            std::uint64_t sent = 0;
            while (std::chrono::steady_clock::now() < until) {
                const std::string tool = sent % 2 == 0 ? "local__echo" : "web__echo";
                const std::string text = "s" + std::to_string(session) + "-" + std::to_string(sent++);
                const auto outcome = call_tool(*client, tool, {{"text", text}});
                answered.fetch_add(1);
                if (!outcome.is_error && !outcome.threw) {
                    succeeded.fetch_add(1);
                    if (outcome.text != text) {
                        unexpected.fetch_add(1);
                    }
                } else if (outcome.threw || outcome.text.rfind("upstream", 0) != 0) {
                    unexpected.fetch_add(1);
                }
            }
        });
    }
    std::thread restarter([&] {
        auto client = connect_client(runner.url(), true);
        while (std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200 + std::rand() % 800));
            (void)call_tool(*client, "local__crash");
        }
    });
    for (auto& caller : callers) {
        caller.join();
    }
    restarter.join();
    EXPECT_EQ(unexpected.load(), 0U) << "a call came back with another call's answer or a wrong error";
    EXPECT_GT(succeeded.load(), answered.load() / 2);
    EXPECT_GT(runner.gateway().metrics().upstream("local").restarts.load(), 0U);
}

}  // namespace
}  // namespace junction::test
