#pragma once

#include <mcp/core/async_fwd.hpp>
#include <mcp/protocol/notification.hpp>

#include <boost/asio/any_io_executor.hpp>

#include <memory>
#include <mutex>
#include <optional>

namespace mcp {
class Context;
}

namespace junction {

class Metrics;

/// Passes the progress an upstream reports for one call on to the client that made the call.
///
/// The upstream's reports arrive on the upstream client's read loop, which must not wait, so
/// push() keeps the newest report and a coroutine sends it through the client's Context. A report
/// that a newer one replaces before it is sent is dropped and counted. The call awaits close()
/// before it answers, so every report reaches the client before the answer and nothing uses the
/// Context after the call ends.
class ProgressRelay : public std::enable_shared_from_this<ProgressRelay> {
   public:
    ProgressRelay(mcp::Context& context, boost::asio::any_io_executor executor, Metrics& metrics);

    ProgressRelay(const ProgressRelay&) = delete;
    ProgressRelay& operator=(const ProgressRelay&) = delete;

    /// Keeps @p progress to send. Called on the upstream client's read loop; never waits.
    void push(const mcp::ProgressNotificationParams& progress);
    /// Takes no more reports, and waits until the report kept last has been sent.
    mcp::Task<void> close();

   private:
    /// Sends the kept reports until none is left.
    static mcp::Task<void> send(std::shared_ptr<ProgressRelay> self);

    mcp::Context& context_;
    const boost::asio::any_io_executor executor_;
    Metrics& metrics_;
    std::mutex mutex_;
    std::optional<mcp::ProgressNotificationParams> pending_;
    /// Whether send() runs.
    bool sending_ = false;
    bool closed_ = false;
};

}  // namespace junction
