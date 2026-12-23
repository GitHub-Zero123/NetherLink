#include "netherlink/host/control.hpp"

#include "netherlink/link/rpc_link.hpp"

#include <asio.hpp>

#include <array>
#include <optional>
#include <utility>

namespace nl::host {

namespace {

using json = nlohmann::json;
using asio::ip::tcp;

constexpr std::uint32_t kMaxFrame = 64U * 1024U * 1024U;

std::array<std::uint8_t, 4> lengthPrefix(const std::size_t size) {
    return {static_cast<std::uint8_t>(size >> 24), static_cast<std::uint8_t>(size >> 16),
            static_cast<std::uint8_t>(size >> 8), static_cast<std::uint8_t>(size)};
}

std::uint32_t readLength(const std::array<std::uint8_t, 4>& bytes) {
    return (std::uint32_t{bytes[0]} << 24) | (std::uint32_t{bytes[1]} << 16) | (std::uint32_t{bytes[2]} << 8)
         | std::uint32_t{bytes[3]};
}

std::string dumpJson(const json& value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

// 一个控制连接：读一个请求帧、交给处理器、写回复帧、关闭。
class Session : public std::enable_shared_from_this<Session> {
public:
    Session(tcp::socket socket, std::string token, ControlHandler handler)
        : socket_(std::move(socket)), token_(std::move(token)), handler_(std::move(handler)) {}

    void start() {
        asio::async_read(socket_, asio::buffer(header_), [self = shared_from_this()](const asio::error_code& error, std::size_t) {
            if (error) {
                return;
            }
            const auto length = readLength(self->header_);
            if (length == 0 || length > kMaxFrame) {
                self->finish(controlFail(makeError(ErrorCode::frame_too_large, "Control request is too large")));
                return;
            }
            self->body_.resize(length);
            asio::async_read(self->socket_, asio::buffer(self->body_), [self](const asio::error_code& readError, std::size_t) {
                if (!readError) {
                    self->dispatch();
                }
            });
        });
    }

private:
    void dispatch() {
        const json request = json::parse(body_, nullptr, false);
        if (!request.is_object() || !request.value("method", json()).is_string()) {
            finish(controlFail(makeError(ErrorCode::protocol_error, "Malformed control request")));
            return;
        }
        if (!link::constantTimeEquals(request.value("token", ""), token_)) {
            finish(controlFail(makeError(ErrorCode::daemon_unavailable, "The daemon rejected the control token",
                                         "Another daemon may own this state directory; run `nlk daemon status`")));
            return;
        }
        const auto method = request.at("method").get<std::string>();
        const auto params = request.value("params", json::object());
        handler_(method, params, [self = shared_from_this()](ControlResponse response) {
            self->finish(std::move(response));
        });
    }

    void finish(ControlResponse response) {
        if (answered_) {
            return;
        }
        answered_   = true;
        reply_      = dumpJson(controlResponseToJson(response));
        replyHeader_ = lengthPrefix(reply_.size());
        const std::array<asio::const_buffer, 2> buffers{asio::buffer(replyHeader_), asio::buffer(reply_)};
        asio::async_write(socket_, buffers, [self = shared_from_this()](const asio::error_code&, std::size_t) {
            asio::error_code ignored;
            self->socket_.shutdown(tcp::socket::shutdown_both, ignored);
            self->socket_.close(ignored);
        });
    }

    tcp::socket                 socket_;
    std::string                 token_;
    ControlHandler              handler_;
    std::array<std::uint8_t, 4> header_{};
    std::string                 body_;
    std::array<std::uint8_t, 4> replyHeader_{};
    std::string                 reply_;
    bool                        answered_ = false;
};

class Server final : public ControlServer, public std::enable_shared_from_this<Server> {
public:
    Server(asio::io_context& io, std::string token, ControlHandler handler)
        : acceptor_(io), token_(std::move(token)), handler_(std::move(handler)) {}

    Result<void> listen(const std::uint16_t port) {
        asio::error_code error;
        const tcp::endpoint endpoint(asio::ip::address_v4::loopback(), port);
        acceptor_.open(endpoint.protocol(), error);
        if (!error) {
            acceptor_.bind(endpoint, error);
        }
        if (!error) {
            acceptor_.listen(asio::socket_base::max_listen_connections, error);
        }
        if (error) {
            return makeError(ErrorCode::daemon_unavailable, "Cannot listen for nlk: " + error.message());
        }
        accept();
        return {};
    }

    [[nodiscard]] std::uint16_t port() const override {
        asio::error_code error;
        return acceptor_.local_endpoint(error).port();
    }

    void stop() override {
        asio::error_code ignored;
        acceptor_.close(ignored);
    }

private:
    void accept() {
        acceptor_.async_accept([weak = weak_from_this()](const asio::error_code& error, tcp::socket socket) {
            auto self = weak.lock();
            if (!self || error == asio::error::operation_aborted) {
                return;
            }
            if (!error) {
                std::make_shared<Session>(std::move(socket), self->token_, self->handler_)->start();
            }
            if (self->acceptor_.is_open()) {
                self->accept();
            }
        });
    }

    tcp::acceptor  acceptor_;
    std::string    token_;
    ControlHandler handler_;
};

} // namespace

ControlResponse controlOk(json result) {
    ControlResponse response;
    response.ok     = true;
    response.result = std::move(result);
    return response;
}

ControlResponse controlFail(Error error, json data, std::string then, std::vector<std::string> userSteps) {
    ControlResponse response;
    response.failure.error     = std::move(error);
    response.failure.data      = std::move(data);
    response.failure.then      = std::move(then);
    response.failure.userSteps = std::move(userSteps);
    return response;
}

json controlResponseToJson(const ControlResponse& response) {
    if (response.ok) {
        return {{"ok", true}, {"result", response.result}};
    }
    const auto& failure = response.failure;
    json error{
        {"code", std::string(toString(failure.error.code))},
        {"message", failure.error.message},
        {"retryable", failure.error.retryable},
    };
    if (!failure.error.hint.empty()) {
        error["hint"] = failure.error.hint;
    }
    if (!failure.then.empty()) {
        error["then"] = failure.then;
    }
    if (!failure.userSteps.empty()) {
        error["user_steps"] = failure.userSteps;
    }
    json value{{"ok", false}, {"error", std::move(error)}};
    if (!failure.data.is_null()) {
        value["data"] = failure.data;
    }
    return value;
}

ControlResponse controlResponseFromJson(const json& value) {
    if (!value.is_object()) {
        return controlFail(makeError(ErrorCode::protocol_error, "The daemon sent a malformed reply"));
    }
    if (value.value("ok", false)) {
        return controlOk(value.value("result", json(nullptr)));
    }
    const auto  error = value.value("error", json::object());
    const auto  code  = errorCodeFromString(error.value("code", "internal_error")).value_or(ErrorCode::internal_error);
    Error       parsed = makeError(code, error.value("message", "The daemon reported an error"), error.value("hint", ""));
    parsed.retryable   = error.value("retryable", false);
    std::vector<std::string> steps;
    if (const auto found = error.find("user_steps"); found != error.end() && found->is_array()) {
        for (const auto& step : *found) {
            if (step.is_string()) {
                steps.push_back(step.get<std::string>());
            }
        }
    }
    return controlFail(std::move(parsed), value.value("data", json(nullptr)), error.value("then", ""), std::move(steps));
}

Result<std::shared_ptr<ControlServer>> ControlServer::start(
    asio::io_context& io, const std::uint16_t port, std::string token, ControlHandler handler
) {
    auto server = std::make_shared<Server>(io, std::move(token), std::move(handler));
    if (auto listened = server->listen(port); !listened) {
        return std::move(listened).error();
    }
    return std::shared_ptr<ControlServer>(std::move(server));
}

ControlResponse controlCall(
    const std::uint16_t port, const std::string& token, const std::string& method, const json& params,
    const std::chrono::milliseconds timeout, std::stop_token stop
) {
    asio::io_context io;
    tcp::socket      socket(io);
    std::optional<ControlResponse> outcome;
    const auto fail = [&outcome](ErrorCode code, std::string message, std::string hint = {}) {
        if (!outcome) {
            outcome = controlFail(makeError(code, std::move(message), std::move(hint)));
        }
    };

    const std::string body   = dumpJson(json{{"token", token}, {"method", method}, {"params", params}});
    const auto        header = lengthPrefix(body.size());
    std::array<std::uint8_t, 4> replyHeader{};
    std::string                 reply;
    bool                        connected = false;

    socket.async_connect(tcp::endpoint(asio::ip::address_v4::loopback(), port), [&](const asio::error_code& error) {
        if (error) {
            fail(ErrorCode::daemon_unavailable, "Cannot reach the nlk daemon: " + error.message());
            return;
        }
        connected = true;
        const std::array<asio::const_buffer, 2> buffers{asio::buffer(header), asio::buffer(body)};
        asio::async_write(socket, buffers, [&](const asio::error_code& writeError, std::size_t) {
            if (writeError) {
                fail(ErrorCode::daemon_unavailable, "The daemon closed the connection: " + writeError.message());
                return;
            }
            asio::async_read(socket, asio::buffer(replyHeader), [&](const asio::error_code& readError, std::size_t) {
                if (readError) {
                    fail(ErrorCode::daemon_unavailable, "The daemon closed the connection without replying",
                         "Check daemon.log in the NetherLink state directory");
                    return;
                }
                const auto length = readLength(replyHeader);
                if (length > kMaxFrame) {
                    fail(ErrorCode::frame_too_large, "The daemon's reply is too large");
                    return;
                }
                reply.resize(length);
                asio::async_read(socket, asio::buffer(reply), [&](const asio::error_code& bodyError, std::size_t) {
                    if (bodyError) {
                        fail(ErrorCode::daemon_unavailable, "The daemon's reply was cut off");
                        return;
                    }
                    outcome = controlResponseFromJson(json::parse(reply, nullptr, false));
                });
            });
        });
    });

    std::stop_callback cancel(stop, [&io] { io.stop(); });
    io.run_for(timeout);
    if (!outcome) {
        fail(connected ? ErrorCode::timeout : ErrorCode::daemon_unavailable,
             connected ? "The daemon did not answer in time" : "Cannot reach the nlk daemon");
    }
    return std::move(*outcome);
}

} // namespace nl::host
