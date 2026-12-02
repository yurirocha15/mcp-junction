#include "progress_relay.hpp"

#include "metrics.hpp"

#include <mcp/core/async.hpp>
#include <mcp/core/context.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <chrono>
#include <exception>

namespace junction {

namespace {

/// How often close() looks whether the last report has been sent.
constexpr std::chrono::milliseconds g_CLOSE_POLL{1};

}  // namespace

ProgressRelay::ProgressRelay(mcp::Context& context, boost::asio::any_io_executor executor,
                             Metrics& metrics)
    : context_(context), executor_(std::move(executor)), metrics_(metrics) {}

void ProgressRelay::push(const mcp::ProgressNotificationParams& progress) {
    {
        std::scoped_lock lock(mutex_);
        if (closed_) {
            metrics_.drop(DroppedKind::eProgress);
            return;
        }
        if (pending_) {
            metrics_.drop(DroppedKind::eProgress);
        }
        pending_ = progress;
        if (sending_) {
            return;
        }
        sending_ = true;
    }
    // Outside the lock: co_spawn may start send() on this thread at once.
    boost::asio::co_spawn(executor_, send(shared_from_this()), boost::asio::detached);
}

mcp::Task<void> ProgressRelay::close() {
    {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        if (!sending_) {
            co_return;
        }
    }
    auto executor = co_await boost::asio::this_coro::executor;
    boost::asio::steady_timer timer(executor);
    for (;;) {
        timer.expires_after(g_CLOSE_POLL);
        boost::system::error_code ignored;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
        std::scoped_lock lock(mutex_);
        if (!sending_) {
            co_return;
        }
    }
}

mcp::Task<void> ProgressRelay::send(std::shared_ptr<ProgressRelay> self) {
    for (;;) {
        // On the heap, so the coroutine frame holds no string across the suspension.
        std::shared_ptr<const mcp::ProgressNotificationParams> report;
        {
            std::scoped_lock lock(self->mutex_);
            if (!self->pending_) {
                self->sending_ = false;
                co_return;
            }
            report =
                std::make_shared<const mcp::ProgressNotificationParams>(std::move(*self->pending_));
            self->pending_.reset();
        }
        try {
            co_await self->context_.report_progress(report->progress, report->total, report->message);
        } catch (const std::exception&) {
            // The client's stream is gone; the call's answer meets the same fate.
            self->metrics_.drop(DroppedKind::eProgress);
        }
    }
}

}  // namespace junction
