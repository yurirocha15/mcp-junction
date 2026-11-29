#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace junction::test {

/// An HTTP answer the scripted upstream sends as it is.
struct ScriptedReply {
    unsigned status = 200;
    std::string content_type = "application/json";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

/// A Streamable HTTP upstream of protocol revision 2026-07-28 whose answers a test writes:
/// each JSON-RPC message goes to the responder, and a message it does not answer gets the
/// default answer (server/discover with the tools capability, notifications with 202, and the
/// tools of tools() for tools/list). For answers no real server would send.
class ScriptedUpstream {
   public:
    using Responder = std::function<std::optional<ScriptedReply>(const nlohmann::json& message)>;

    /// An HTTP request as it arrived, header names in lower case.
    struct Request {
        std::string method;
        std::string target;
        std::map<std::string, std::string> headers;
        std::string body;
    };
    /// Answers a request before it is read as JSON-RPC, for a server that is not an MCP one.
    using HttpResponder = std::function<std::optional<ScriptedReply>(const Request& request)>;

    explicit ScriptedUpstream(Responder responder = {});
    ~ScriptedUpstream();

    ScriptedUpstream(const ScriptedUpstream&) = delete;
    ScriptedUpstream& operator=(const ScriptedUpstream&) = delete;

    [[nodiscard]] std::uint16_t port() const { return port_; }
    [[nodiscard]] std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/mcp";
    }

    /// Sets what tools/list answers with by default.
    void set_tools(nlohmann::json tools);
    /// Sets the responder that sees every request first; set it before the first request.
    void set_http_responder(HttpResponder responder);
    /// Requests seen, by method.
    [[nodiscard]] std::uint64_t requests(const std::string& method) const;

    /// The JSON-RPC answer for @p message carrying @p result.
    static ScriptedReply result(const nlohmann::json& message, nlohmann::json result);
    /// The JSON-RPC error answer for @p message.
    static ScriptedReply error(const nlohmann::json& message, int code, const std::string& text);

   private:
    struct State;
    std::shared_ptr<State> state_;
    std::thread thread_;
    std::uint16_t port_ = 0;
};

/// A plain HTTP answer, for tests that read the wire.
struct HttpResult {
    unsigned status = 0;
    std::map<std::string, std::string> headers;  ///< Lower-case names.
    std::string body;
};

/// Sends one HTTP request to 127.0.0.1:@p port and reads the answer; throws when the connection
/// fails.
HttpResult http_request(std::uint16_t port, const std::string& method, const std::string& target,
                        const std::vector<std::pair<std::string, std::string>>& headers = {},
                        const std::string& body = {});

}  // namespace junction::test
