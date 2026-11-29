#include "scripted_upstream.hpp"

#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <cctype>

namespace junction::test {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

struct ScriptedUpstream::State {
    Responder responder;
    HttpResponder http_responder;
    asio::io_context io;
    tcp::acceptor acceptor{io};
    std::atomic<bool> stopping{false};
    mutable std::mutex mutex;
    nlohmann::json tools = nlohmann::json::array();
    std::map<std::string, std::uint64_t> counts;
    std::vector<std::thread> connections;
    std::vector<std::shared_ptr<tcp::socket>> sockets;

    ScriptedReply answer(const nlohmann::json& message) {
        {
            std::scoped_lock lock(mutex);
            ++counts[message.value("method", std::string("(response)"))];
        }
        if (responder) {
            if (auto reply = responder(message)) {
                return *reply;
            }
        }
        const std::string method = message.value("method", std::string());
        if (!message.contains("id")) {
            ScriptedReply accepted;
            accepted.status = 202;
            return accepted;
        }
        if (method == "server/discover") {
            return ScriptedUpstream::result(
                message,
                {{"resultType", "complete"},
                 {"supportedVersions", {"2026-07-28"}},
                 {"capabilities", {{"tools", nlohmann::json::object()}}},
                 {"_meta",
                  {{"io.modelcontextprotocol/serverInfo", {{"name", "scripted"}, {"version", "1"}}}}}});
        }
        if (method == "tools/list") {
            std::scoped_lock lock(mutex);
            return ScriptedUpstream::result(message, {{"tools", tools}});
        }
        return ScriptedUpstream::error(message, -32601, "Method not found: " + method);
    }

    void serve(std::shared_ptr<tcp::socket> socket) {
        beast::flat_buffer buffer;
        for (;;) {
            http::request_parser<http::string_body> parser;
            parser.body_limit(64 * 1024 * 1024);
            boost::system::error_code error;
            http::read(*socket, buffer, parser, error);
            if (error) {
                return;
            }
            const auto& request = parser.get();
            ScriptedReply reply;
            std::optional<ScriptedReply> raw;
            HttpResponder http_responder;
            {
                std::scoped_lock lock(mutex);
                http_responder = this->http_responder;
            }
            if (http_responder) {
                Request seen;
                seen.method = std::string(request.method_string());
                seen.target = std::string(request.target());
                for (const auto& field : request) {
                    std::string name(field.name_string());
                    std::transform(name.begin(), name.end(), name.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    seen.headers[name] = std::string(field.value());
                }
                seen.body = request.body();
                raw = http_responder(seen);
            }
            try {
                reply = raw ? std::move(*raw) : answer(nlohmann::json::parse(request.body()));
            } catch (const std::exception& parse_error) {
                reply.status = 400;
                reply.body = parse_error.what();
            }
            http::response<http::string_body> response{static_cast<http::status>(reply.status),
                                                       request.version()};
            if (!reply.body.empty() || reply.status == 200) {
                response.set(http::field::content_type, reply.content_type);
            }
            for (const auto& [name, value] : reply.headers) {
                response.set(name, value);
            }
            response.body() = std::move(reply.body);
            response.keep_alive(request.keep_alive());
            response.prepare_payload();
            http::write(*socket, response, error);
            if (error || !request.keep_alive()) {
                return;
            }
        }
    }
};

ScriptedUpstream::ScriptedUpstream(Responder responder) : state_(std::make_shared<State>()) {
    state_->responder = std::move(responder);
    state_->tools.push_back(
        {{"name", "echo"},
         {"description", "echo"},
         {"inputSchema", {{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}}}}});
    const tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), 0);
    state_->acceptor.open(endpoint.protocol());
    state_->acceptor.set_option(asio::socket_base::reuse_address(true));
    state_->acceptor.bind(endpoint);
    state_->acceptor.listen();
    port_ = state_->acceptor.local_endpoint().port();
    thread_ = std::thread([state = state_] {
        while (!state->stopping) {
            auto socket = std::make_shared<tcp::socket>(state->io);
            boost::system::error_code error;
            state->acceptor.accept(*socket, error);
            if (error) {
                if (state->stopping) {
                    return;
                }
                continue;
            }
            std::scoped_lock lock(state->mutex);
            state->sockets.push_back(socket);
            state->connections.emplace_back([state, socket] { state->serve(socket); });
        }
    });
}

ScriptedUpstream::~ScriptedUpstream() {
    state_->stopping = true;
    boost::system::error_code ignored;
    // Wakes the blocked accept.
    {
        tcp::socket poke(state_->io);
        poke.connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port_), ignored);
    }
    thread_.join();
    state_->acceptor.close(ignored);
    std::vector<std::thread> connections;
    {
        std::scoped_lock lock(state_->mutex);
        for (const auto& socket : state_->sockets) {
            socket->shutdown(tcp::socket::shutdown_both, ignored);
            socket->close(ignored);
        }
        connections = std::move(state_->connections);
    }
    for (auto& connection : connections) {
        connection.join();
    }
}

void ScriptedUpstream::set_tools(nlohmann::json tools) {
    std::scoped_lock lock(state_->mutex);
    state_->tools = std::move(tools);
}

void ScriptedUpstream::set_http_responder(HttpResponder responder) {
    std::scoped_lock lock(state_->mutex);
    state_->http_responder = std::move(responder);
}

std::uint64_t ScriptedUpstream::requests(const std::string& method) const {
    std::scoped_lock lock(state_->mutex);
    const auto it = state_->counts.find(method);
    return it == state_->counts.end() ? 0 : it->second;
}

ScriptedReply ScriptedUpstream::result(const nlohmann::json& message, nlohmann::json result) {
    ScriptedReply reply;
    reply.body =
        nlohmann::json{{"jsonrpc", "2.0"}, {"id", message.at("id")}, {"result", std::move(result)}}
            .dump();
    return reply;
}

ScriptedReply ScriptedUpstream::error(const nlohmann::json& message, int code,
                                      const std::string& text) {
    ScriptedReply reply;
    reply.body = nlohmann::json{{"jsonrpc", "2.0"},
                                {"id", message.at("id")},
                                {"error", {{"code", code}, {"message", text}}}}
                     .dump();
    return reply;
}

HttpResult http_request(std::uint16_t port, const std::string& method, const std::string& target,
                        const std::vector<std::pair<std::string, std::string>>& headers,
                        const std::string& body) {
    asio::io_context io;
    beast::tcp_stream stream(io);
    stream.expires_after(std::chrono::seconds(30));
    stream.connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
    http::request<http::string_body> request{http::string_to_verb(method), target, 11};
    request.set(http::field::host, "127.0.0.1:" + std::to_string(port));
    for (const auto& [name, value] : headers) {
        request.set(name, value);
    }
    request.body() = body;
    request.prepare_payload();
    http::write(stream, request);
    beast::flat_buffer buffer;
    http::response_parser<http::string_body> parser;
    parser.body_limit(64 * 1024 * 1024);
    boost::system::error_code error;
    http::read(stream, buffer, parser, error);
    if (error && error != http::error::end_of_stream) {
        throw boost::system::system_error(error);
    }
    HttpResult result;
    result.status = parser.get().result_int();
    for (const auto& field : parser.get()) {
        std::string name(field.name_string());
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        result.headers[name] = std::string(field.value());
    }
    result.body = parser.get().body();
    boost::system::error_code ignored;
    stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
    return result;
}

}  // namespace junction::test
