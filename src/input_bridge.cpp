#include "input_bridge.hpp"

#include <mcp/core/async.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/core/context.hpp>
#include <mcp/protocol/elicitation.hpp>
#include <mcp/protocol/roots.hpp>
#include <mcp/protocol/sampling.hpp>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace junction {

namespace methods = mcp::constants::methods;

/// One question of the upstream, from the answerer to run() and back.
struct InputBridge::Question {
    Question(const boost::asio::strand<boost::asio::any_io_executor>& strand, std::string method_name,
             nlohmann::json request_params)
        : method(std::move(method_name)), params(std::move(request_params)), wake(strand) {}

    const std::string method;
    const nlohmann::json params;
    // Used on the strand only.
    /// Wakes hand_over() once the question is answered.
    boost::asio::steady_timer wake;
    bool answered = false;
    nlohmann::json answer;
    std::exception_ptr failure;
};

std::optional<mcp::ClientCapabilities> InputBridge::relayable(const mcp::ClientCapabilities* declared) {
    if (declared == nullptr || (!declared->elicitation && !declared->sampling && !declared->roots)) {
        return std::nullopt;
    }
    mcp::ClientCapabilities capabilities;
    capabilities.elicitation = declared->elicitation;
    capabilities.sampling = declared->sampling;
    if (declared->roots) {
        // The gateway passes on roots/list, not the client's notice that its roots changed.
        capabilities.roots.emplace();
    }
    return capabilities;
}

InputBridge::InputBridge(const boost::asio::any_io_executor& executor,
                         std::chrono::milliseconds call_timeout)
    : strand_(boost::asio::make_strand(executor)), call_timeout_(call_timeout), wake_(strand_) {}

std::shared_ptr<const mcp::InputAnswerer> InputBridge::answerer(mcp::ClientCapabilities capabilities) {
    auto answerer = std::make_shared<mcp::InputAnswerer>();
    answerer->capabilities = std::move(capabilities);
    answerer->answer = [self = shared_from_this()](
                           std::string_view method,
                           const nlohmann::json& params) -> mcp::Task<nlohmann::json> {
        auto question = std::make_shared<Question>(self->strand_, std::string(method), params);
        return boost::asio::co_spawn(self->strand_, hand_over(self, std::move(question)),
                                     boost::asio::use_awaitable);
    };
    return answerer;
}

mcp::Task<nlohmann::json> InputBridge::run(std::shared_ptr<InputBridge> self,
                                           mcp::Task<nlohmann::json> request, mcp::Context& context,
                                           mcp::CancellationToken cancel) {
    boost::asio::co_spawn(self->strand_, std::move(request),
                          boost::asio::bind_executor(
                              self->strand_, [self](std::exception_ptr failure, nlohmann::json result) {
                                  self->done_ = true;
                                  self->failure_ = std::move(failure);
                                  self->result_ = std::move(result);
                                  self->wake_.cancel();
                              }));
    auto deadline = Clock::now() + self->call_timeout_;
    for (;;) {
        auto question = co_await boost::asio::co_spawn(self->strand_, next(self, deadline, cancel),
                                                       boost::asio::use_awaitable);
        if (!question) {
            break;
        }
        const auto asked = Clock::now();
        auto answer = std::make_shared<nlohmann::json>();
        std::exception_ptr failure;
        try {
            *answer = co_await ask(context, question);
        } catch (...) {
            failure = std::current_exception();
        }
        deadline += Clock::now() - asked;
        co_await boost::asio::co_spawn(self->strand_, deliver(question, answer, failure),
                                       boost::asio::use_awaitable);
    }
    co_return co_await boost::asio::co_spawn(self->strand_, finish(self), boost::asio::use_awaitable);
}

mcp::Task<nlohmann::json> InputBridge::hand_over(std::shared_ptr<InputBridge> self,
                                                 std::shared_ptr<Question> question) {
    if (self->finished_) {
        throw std::runtime_error("the call that the question belongs to has ended");
    }
    if (self->question_) {
        // The upstream client asks the questions of one call one at a time.
        throw std::runtime_error("another question of the call is not answered yet");
    }
    self->question_ = question;
    self->wake_.cancel();
    while (!question->answered) {
        question->wake.expires_at(Clock::time_point::max());
        boost::system::error_code ignored;
        co_await question->wake.async_wait(
            boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
    if (question->failure) {
        std::rethrow_exception(question->failure);
    }
    co_return std::move(question->answer);
}

mcp::Task<std::shared_ptr<InputBridge::Question>> InputBridge::next(std::shared_ptr<InputBridge> self,
                                                                    Clock::time_point deadline,
                                                                    mcp::CancellationToken cancel) {
    while (!self->done_ && !self->question_) {
        if (!self->timed_out_.load() && Clock::now() >= deadline) {
            self->timed_out_.store(true);
            cancel.cancel("the upstream did not answer within the call timeout");
        }
        self->wake_.expires_at(self->timed_out_.load() ? Clock::time_point::max() : deadline);
        boost::system::error_code ignored;
        co_await self->wake_.async_wait(
            boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
    if (self->done_) {
        co_return nullptr;
    }
    co_return std::exchange(self->question_, nullptr);
}

mcp::Task<void> InputBridge::deliver(std::shared_ptr<Question> question,
                                     std::shared_ptr<nlohmann::json> answer,
                                     std::exception_ptr failure) {
    question->answer = std::move(*answer);
    question->failure = std::move(failure);
    question->answered = true;
    question->wake.cancel();
    co_return;
}

mcp::Task<nlohmann::json> InputBridge::finish(std::shared_ptr<InputBridge> self) {
    self->finished_ = true;
    if (auto question = std::exchange(self->question_, nullptr)) {
        question->failure = std::make_exception_ptr(
            std::runtime_error("the call that the question belongs to has ended"));
        question->answered = true;
        question->wake.cancel();
    }
    if (self->failure_) {
        std::rethrow_exception(self->failure_);
    }
    co_return std::move(self->result_);
}

mcp::Task<nlohmann::json> InputBridge::ask(mcp::Context& context,
                                           std::shared_ptr<const Question> question) {
    if (question->method == methods::g_ELICITATION_CREATE) {
        auto params = std::make_shared<const mcp::ElicitRequestParams>(
            question->params.get<mcp::ElicitRequestParams>());
        // The upstream checks the answer against its own schema.
        mcp::InputOptions options;
        options.validate_content = false;
        co_return nlohmann::json(co_await context.elicit(*params, options));
    }
    if (question->method == methods::g_SAMPLING_CREATE_MESSAGE) {
        auto params = std::make_shared<const mcp::CreateMessageRequestParams>(
            question->params.get<mcp::CreateMessageRequestParams>());
        co_return nlohmann::json(co_await context.sample_llm(*params));
    }
    if (question->method == methods::g_ROOTS_LIST) {
        co_return nlohmann::json(co_await context.request_roots());
    }
    throw std::runtime_error("the gateway does not pass on " + question->method + " to its clients");
}

}  // namespace junction
