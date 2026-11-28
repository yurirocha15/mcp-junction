#pragma once

#include <mcp/core/executor.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace junction {

/// One answer of the admin listener.
struct AdminResponse {
    unsigned status = 200;
    std::string content_type = "text/plain; charset=utf-8";
    std::string body;
};

/// A small HTTP listener for operators, apart from the MCP endpoint: it answers GET requests
/// with what @p handler returns for the request's path. Requests are small and answered one at
/// a time per connection; a connection idle for ten seconds is closed.
class AdminServer {
   public:
    using Handler = std::function<AdminResponse(std::string_view path)>;

    AdminServer(const mcp::Executor& executor, Handler handler);
    ~AdminServer();

    AdminServer(const AdminServer&) = delete;
    AdminServer& operator=(const AdminServer&) = delete;

    /// Binds @p host and @p port (0 lets the system choose) and starts accepting. Throws
    /// std::system_error when the address cannot be bound.
    void start(const std::string& host, std::uint16_t port);

    /// The port it listens on, once started.
    [[nodiscard]] std::uint16_t port() const;

    /// Stops accepting and closes the open connections.
    void close();

   private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace junction
