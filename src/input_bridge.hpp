#pragma once

#include <mcp/client/cancellation_token.hpp>
#include <mcp/client/request_options.hpp>
#include <mcp/core/async_fwd.hpp>
#include <mcp/protocol/capabilities.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <optional>

namespace mcp {
class Context;
}

namespace junction {

/// How long the gateway waits for a client to answer one question an upstream asks.
inline constexpr std::chrono::minutes g_QUESTION_WAIT{5};

/// Asks the client of one call the questions the call's upstream asks in its `input_required`
/// results: elicitation, sampling and roots requests.
///
/// The upstream client runs an answer on a strand of its own and stops waiting for it when the
/// call's deadline passes, so the questions are not asked from there. The answerer hands each
/// question to run(), which runs in the call's own coroutine: it asks the client while the upstream
/// request waits, and returns only once the request and the question it asks have ended, so the
/// client's Context is never used after the call.
///
/// Time spent waiting for the client's answers does not count against the call timeout: run()
/// cancels the request when the rest of the time passes it.
class InputBridge : public std::enable_shared_from_this<InputBridge> {
   public:
    /// The capabilities of @p declared that the gateway can answer for an upstream: elicitation,
    /// sampling and roots without list changes. Empty when @p declared holds none of them.
    static std::optional<mcp::ClientCapabilities> relayable(const mcp::ClientCapabilities* declared);

    InputBridge(const boost::asio::any_io_executor& executor, std::chrono::milliseconds call_timeout);

    InputBridge(const InputBridge&) = delete;
    InputBridge& operator=(const InputBridge&) = delete;

    /// The answerer of the upstream request: it declares @p capabilities and hands each question
    /// to run().
    [[nodiscard]] std::shared_ptr<const mcp::InputAnswerer> answerer(
        mcp::ClientCapabilities capabilities);

    /// Runs @p request, asking @p context each question the answerer hands over, and returns its
    /// result or rethrows its failure. Cancels @p cancel when the time not spent waiting for the
    /// client passes the call timeout.
    static mcp::Task<nlohmann::json> run(std::shared_ptr<InputBridge> self,
                                         mcp::Task<nlohmann::json> request, mcp::Context& context,
                                         mcp::CancellationToken cancel);

    /// Whether run() cancelled the request for the call timeout.
    [[nodiscard]] bool timed_out() const { return timed_out_.load(); }

   private:
    struct Question;
    using Clock = std::chrono::steady_clock;

    /// Hands @p question to run() and waits for its answer, on the strand.
    static mcp::Task<nlohmann::json> hand_over(std::shared_ptr<InputBridge> self,
                                               std::shared_ptr<Question> question);
    /// The next question to ask, or null once the request has ended; on the strand.
    static mcp::Task<std::shared_ptr<Question>> next(std::shared_ptr<InputBridge> self,
                                                     Clock::time_point deadline,
                                                     mcp::CancellationToken cancel);
    /// Gives @p question its answer, or @p failure; on the strand.
    static mcp::Task<void> deliver(std::shared_ptr<Question> question,
                                   std::shared_ptr<nlohmann::json> answer, std::exception_ptr failure);
    /// Refuses questions from now on and returns the request's result; on the strand.
    static mcp::Task<nlohmann::json> finish(std::shared_ptr<InputBridge> self);
    /// Asks the client @p question; in the call's coroutine.
    static mcp::Task<nlohmann::json> ask(mcp::Context& context,
                                         std::shared_ptr<const Question> question);

    boost::asio::strand<boost::asio::any_io_executor> strand_;
    const std::chrono::milliseconds call_timeout_;
    std::atomic<bool> timed_out_{false};

    // Used on strand_ only.
    /// Wakes next() for a question or the end of the request.
    boost::asio::steady_timer wake_;
    bool done_ = false;
    bool finished_ = false;
    std::exception_ptr failure_;
    nlohmann::json result_;
    /// A question handed over that next() has not taken yet.
    std::shared_ptr<Question> question_;
};

}  // namespace junction
