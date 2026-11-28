#include "admin.hpp"

#include <mcp/core/async.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <system_error>

namespace junction {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

namespace {

constexpr std::chrono::seconds g_IDLE_TIMEOUT{10};
constexpr std::uint32_t g_MAX_HEADER_BYTES = 8 * 1024;
constexpr std::uint64_t g_MAX_BODY_BYTES = 1024;
constexpr int g_MAX_REQUESTS_PER_CONNECTION = 100;

}  // namespace

struct AdminServer::State : std::enable_shared_from_this<AdminServer::State> {
    State(const mcp::Executor& exec, Handler answer)
        : executor(exec), handler(std::move(answer)), acceptor(exec.get()) {}

    mcp::Executor executor;
    Handler handler;
    tcp::acceptor acceptor;
    std::atomic<std::uint16_t> bound_port{0};
    std::atomic<bool> closed{false};
    std::mutex mutex;
    std::set<std::shared_ptr<beast::tcp_stream>> connections;

    mcp::Task<void> accept_loop() {
        auto self = shared_from_this();
        while (!closed) {
            boost::system::error_code error;
            tcp::socket socket =
                co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                if (closed || error == asio::error::operation_aborted) {
                    co_return;
                }
                continue;
            }
            auto stream = std::make_shared<beast::tcp_stream>(std::move(socket));
            {
                std::scoped_lock lock(mutex);
                connections.insert(stream);
            }
            asio::co_spawn(executor.get(), serve(stream), asio::detached);
        }
    }

    mcp::Task<void> serve(std::shared_ptr<beast::tcp_stream> stream) {
        auto self = shared_from_this();
        beast::flat_buffer buffer;
        for (int served = 0; served < g_MAX_REQUESTS_PER_CONNECTION && !closed; ++served) {
            auto parser = std::make_shared<http::request_parser<http::string_body>>();
            parser->header_limit(g_MAX_HEADER_BYTES);
            parser->body_limit(g_MAX_BODY_BYTES);
            stream->expires_after(g_IDLE_TIMEOUT);
            boost::system::error_code error;
            co_await http::async_read(*stream, buffer, *parser,
                                      asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                break;
            }
            auto response = std::make_shared<http::response<http::string_body>>();
            const bool keep_alive = answer(parser->get(), *response);
            stream->expires_after(g_IDLE_TIMEOUT);
            co_await http::async_write(*stream, *response,
                                       asio::redirect_error(asio::use_awaitable, error));
            if (error || !keep_alive) {
                break;
            }
        }
        boost::system::error_code ignored;
        stream->socket().shutdown(tcp::socket::shutdown_both, ignored);
        stream->close();
        std::scoped_lock lock(mutex);
        connections.erase(stream);
    }

    bool answer(const http::request<http::string_body>& request,
                http::response<http::string_body>& response) {
        response.version(request.version());
        response.set(http::field::server, "mcp-junction");
        if (request.method() != http::verb::get && request.method() != http::verb::head) {
            response.result(http::status::method_not_allowed);
            response.set(http::field::allow, "GET, HEAD");
            response.set(http::field::content_type, "text/plain; charset=utf-8");
            response.body() = "method not allowed\n";
        } else {
            std::string_view target(request.target().data(), request.target().size());
            const auto query = target.find('?');
            AdminResponse result;
            try {
                result = handler(target.substr(0, query));
            } catch (const std::exception&) {
                result.status = 500;
                result.body = "internal error\n";
            }
            response.result(static_cast<http::status>(result.status));
            response.set(http::field::content_type, result.content_type);
            if (request.method() == http::verb::get) {
                response.body() = std::move(result.body);
            }
        }
        response.keep_alive(request.keep_alive());
        response.prepare_payload();
        return request.keep_alive();
    }
};

AdminServer::AdminServer(const mcp::Executor& executor, Handler handler)
    : state_(std::make_shared<State>(executor, std::move(handler))) {}

AdminServer::~AdminServer() { close(); }

void AdminServer::start(const std::string& host, std::uint16_t port) {
    boost::system::error_code error;
    const auto address = asio::ip::make_address(host == "localhost" ? "127.0.0.1" : host, error);
    if (error) {
        throw std::system_error(error, "admin listener address " + host);
    }
    const tcp::endpoint endpoint(address, port);
    state_->acceptor.open(endpoint.protocol());
    state_->acceptor.set_option(asio::socket_base::reuse_address(true));
    state_->acceptor.bind(endpoint, error);
    if (error) {
        throw std::system_error(error, "admin listener " + host + ":" + std::to_string(port));
    }
    state_->acceptor.listen();
    state_->bound_port = state_->acceptor.local_endpoint().port();
    asio::co_spawn(state_->executor.get(), state_->accept_loop(), asio::detached);
}

std::uint16_t AdminServer::port() const { return state_->bound_port.load(); }

void AdminServer::close() {
    if (state_->closed.exchange(true)) {
        return;
    }
    auto state = state_;
    // The acceptor and the streams belong to the event loop: close them there.
    asio::post(state->executor.get(), [state] {
        boost::system::error_code ignored;
        state->acceptor.close(ignored);
        std::scoped_lock lock(state->mutex);
        for (const auto& stream : state->connections) {
            stream->socket().shutdown(tcp::socket::shutdown_both, ignored);
            stream->close();
        }
        state->connections.clear();
    });
}

}  // namespace junction
