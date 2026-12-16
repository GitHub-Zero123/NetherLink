#include "netherlink/agent/runtime_hub.hpp"

#include "netherlink/common/bytes.hpp"
#include "netherlink/proto/frame.hpp"
#include "netherlink/proto/jsonrpc.hpp"

#include <asio.hpp>

#include <array>
#include <deque>
#include <random>
#include <unordered_map>
#include <variant>

namespace nl::agent {

namespace {

using json = nlohmann::json;
using tcp  = asio::ip::tcp;

std::string randomToken() {
    std::random_device device; // Android libc++ 使用 /dev/urandom；Windows 使用 RtlGenRandom
    std::uniform_int_distribution<unsigned> byte(0, 255);
    Bytes bytes(16);
    for (auto& value : bytes) {
        value = static_cast<std::uint8_t>(byte(device));
    }
    return toHex(bytes);
}

class HubImpl;

class Connection : public std::enable_shared_from_this<Connection> {
public:
    Connection(tcp::socket socket, std::weak_ptr<HubImpl> hub, std::uint64_t serial)
        : socket_(std::move(socket)), hubTimer_(socket_.get_executor()), hub_(std::move(hub)), serial_(serial) {}

    void start(std::chrono::milliseconds helloTimeout);
    void send(std::string_view text);
    void close();

    [[nodiscard]] bool          authenticated() const noexcept { return authenticated_; }
    void                        markAuthenticated() { authenticated_ = true; hubTimer_.cancel(); }
    [[nodiscard]] std::uint64_t serial() const noexcept { return serial_; }

private:
    void doRead();
    void doWrite();

    tcp::socket                    socket_;
    asio::steady_timer             hubTimer_;
    std::weak_ptr<HubImpl>         hub_;
    std::uint64_t                  serial_;
    proto::JsonFrameDecoder        decoder_;
    std::array<std::uint8_t, 16384> buffer_{};
    std::deque<Bytes>              writes_;
    bool                           authenticated_ = false;
    bool                           closed_        = false;
};

class HubImpl final : public RuntimeHub, public std::enable_shared_from_this<HubImpl> {
public:
    HubImpl(asio::io_context& io, RuntimeHubOptions options) : io_(io), acceptor_(io), options_(std::move(options)) {}

    Result<std::uint16_t> start() override {
        asio::error_code error;
        const tcp::endpoint endpoint(asio::ip::make_address(options_.bindAddress, error), options_.port);
        if (error) {
            return makeError(ErrorCode::invalid_argument, "Invalid runtime bind address: " + error.message());
        }
        acceptor_.open(endpoint.protocol(), error);
        if (!error) {
            acceptor_.bind(endpoint, error);
        }
        if (!error) {
            acceptor_.listen(asio::socket_base::max_listen_connections, error);
        }
        if (error) {
            return makeError(ErrorCode::internal_error, "Cannot listen for the game runtime: " + error.message());
        }
        port_ = acceptor_.local_endpoint().port();
        doAccept();
        return port_;
    }

    void stop() override {
        asio::error_code ignored;
        acceptor_.close(ignored);
        dropActive("agent is stopping");
    }

    std::string openSession() override {
        token_ = randomToken();
        ++sessions_;
        dropActive("a new game session was opened");
        hello_ = json();
        return token_;
    }

    void request(std::string method, json params, std::chrono::milliseconds timeout, RuntimeResponse callback) override {
        if (!active_) {
            callback(makeError(ErrorCode::game_not_running, "The game runtime is not connected",
                               "Launch the game first; the runtime connects once the engine is ready"));
            return;
        }
        const std::int64_t id = nextId_++;
        auto               timer = std::make_shared<asio::steady_timer>(io_, timeout);
        pending_.emplace(id, Pending{std::move(callback), timer, active_->serial()});
        active_->send(proto::serialize(proto::RpcRequest{id, std::move(method), std::move(params)}));
        timer->async_wait([weak = weak_from_this(), id](const asio::error_code& error) {
            if (error) {
                return; // 已取消：响应先到
            }
            if (auto self = weak.lock()) {
                self->finish(id, makeError(ErrorCode::timeout, "The game runtime did not answer in time",
                                           "The code may still be running inside the game"));
            }
        });
    }

    json status() const override {
        return {
            {"listening_port", port_},
            {"session_open", !token_.empty()},
            {"sessions", sessions_},
            {"connected", active_ != nullptr},
            {"hello", hello_},
            {"pending", pending_.size()},
            {"completed", completed_},
            {"rejected_connections", rejected_},
        };
    }

    // ---- Connection 回调（io 线程） ----

    void onFrame(const std::shared_ptr<Connection>& connection, const std::string& text) {
        auto parsed = proto::parseRpcMessage(text);
        if (!parsed) {
            reject(connection);
            return;
        }
        auto& message = parsed.value();
        if (!connection->authenticated()) {
            const auto* note = std::get_if<proto::RpcNotification>(&message);
            if (note == nullptr || note->method != "runtime.hello" || token_.empty()
                || !note->params.is_object() || note->params.value("token", "") != token_) {
                reject(connection);
                return;
            }
            connection->markAuthenticated();
            if (active_ && active_ != connection) {
                auto previous = active_;
                active_.reset();
                failPendingOf(previous->serial(), "The game runtime reconnected");
                previous->close();
            }
            active_ = connection;
            hello_  = note->params;
            hello_.erase("token"); // 状态里不暴露令牌
            return;
        }
        if (const auto* response = std::get_if<proto::RpcResponse>(&message)) {
            if (!std::holds_alternative<std::int64_t>(response->id)) {
                return;
            }
            const auto id = std::get<std::int64_t>(response->id);
            if (response->error) {
                finish(id, proto::fromRpcError(*response->error));
            } else {
                finish(id, response->result.value_or(json(nullptr)));
            }
        }
        if (const auto* note = std::get_if<proto::RpcNotification>(&message); note != nullptr && onNotification_) {
            onNotification_(note->method, note->params);
        }
    }

    void setNotificationHandler(std::function<void(const std::string&, const json&)> handler) override {
        onNotification_ = std::move(handler);
    }

    void onClosed(const std::shared_ptr<Connection>& connection) {
        if (active_ == connection) {
            active_.reset();
            failPendingOf(connection->serial(), "The game runtime disconnected");
        }
    }

    void onHelloTimeout(const std::shared_ptr<Connection>& connection) {
        if (!connection->authenticated()) {
            reject(connection);
        }
    }

private:
    struct Pending {
        RuntimeResponse                     callback;
        std::shared_ptr<asio::steady_timer> timer;
        std::uint64_t                       connection;
    };

    void doAccept() {
        acceptor_.async_accept([weak = weak_from_this()](const asio::error_code& error, tcp::socket socket) {
            auto self = weak.lock();
            if (!self || error == asio::error::operation_aborted) {
                return;
            }
            if (!error) {
                asio::error_code ignored;
                socket.set_option(tcp::no_delay(true), ignored);
                auto connection = std::make_shared<Connection>(std::move(socket), self, ++self->connectionSerial_);
                connection->start(self->options_.helloTimeout);
            }
            self->doAccept();
        });
    }

    void reject(const std::shared_ptr<Connection>& connection) {
        ++rejected_;
        if (active_ == connection) {
            active_.reset();
            failPendingOf(connection->serial(), "The game runtime sent an invalid message");
        }
        connection->close();
    }

    void dropActive(const std::string& reason) {
        if (active_) {
            auto previous = active_;
            active_.reset();
            failPendingOf(previous->serial(), reason);
            previous->close();
        }
    }

    void finish(const std::int64_t id, Result<json> outcome) {
        const auto found = pending_.find(id);
        if (found == pending_.end()) {
            return; // 已超时或已失败
        }
        auto entry = std::move(found->second);
        pending_.erase(found);
        entry.timer->cancel();
        ++completed_;
        entry.callback(std::move(outcome));
    }

    void failPendingOf(const std::uint64_t connection, const std::string& reason) {
        std::vector<std::int64_t> ids;
        for (const auto& [id, entry] : pending_) {
            if (entry.connection == connection) {
                ids.push_back(id);
            }
        }
        for (const auto id : ids) {
            finish(id, makeError(ErrorCode::game_not_running, reason,
                                 "The request may or may not have run; query the game state before retrying"));
        }
    }

    asio::io_context&                          io_;
    tcp::acceptor                              acceptor_;
    RuntimeHubOptions                          options_;
    std::uint16_t                              port_ = 0;
    std::string                                token_;
    std::uint64_t                              sessions_ = 0;
    std::shared_ptr<Connection>                active_;
    json                                       hello_;
    std::unordered_map<std::int64_t, Pending> pending_;
    std::int64_t                               nextId_ = 1;
    std::uint64_t                              connectionSerial_ = 0;
    std::uint64_t                              completed_ = 0;
    std::uint64_t                              rejected_ = 0;
    std::function<void(const std::string&, const json&)> onNotification_;
};

void Connection::start(const std::chrono::milliseconds helloTimeout) {
    hubTimer_.expires_after(helloTimeout);
    hubTimer_.async_wait([self = shared_from_this()](const asio::error_code& error) {
        if (!error) {
            if (auto hub = self->hub_.lock()) {
                hub->onHelloTimeout(self);
            }
        }
    });
    doRead();
}

void Connection::doRead() {
    socket_.async_read_some(asio::buffer(buffer_), [self = shared_from_this()](const asio::error_code& error,
                                                                             const std::size_t read) {
        auto hub = self->hub_.lock();
        if (error || !hub) {
            self->close();
            if (hub) {
                hub->onClosed(self);
            }
            return;
        }
        std::vector<std::string> frames;
        auto pushed = self->decoder_.push(std::span<const std::uint8_t>(self->buffer_.data(), read), frames);
        for (const auto& frame : frames) {
            if (self->closed_) {
                break;
            }
            hub->onFrame(self, frame);
        }
        if (!pushed || self->closed_) {
            self->close();
            hub->onClosed(self);
            return;
        }
        self->doRead();
    });
}

void Connection::send(const std::string_view text) {
    auto frame = proto::encodeJsonFrame(text);
    if (!frame || closed_) {
        return;
    }
    writes_.push_back(std::move(frame).value());
    if (writes_.size() == 1) {
        doWrite();
    }
}

void Connection::doWrite() {
    asio::async_write(socket_, asio::buffer(writes_.front()),
                      [self = shared_from_this()](const asio::error_code& error, std::size_t) {
                          if (error) {
                              self->close();
                              return; // 读循环会发现断开并通知 hub
                          }
                          self->writes_.pop_front();
                          if (!self->writes_.empty()) {
                              self->doWrite();
                          }
                      });
}

void Connection::close() {
    if (closed_) {
        return;
    }
    closed_ = true;
    asio::error_code ignored;
    hubTimer_.cancel();
    socket_.shutdown(tcp::socket::shutdown_both, ignored);
    socket_.close(ignored);
}

} // namespace

std::shared_ptr<RuntimeHub> RuntimeHub::create(asio::io_context& io, RuntimeHubOptions options) {
    return std::make_shared<HubImpl>(io, std::move(options));
}

} // namespace nl::agent
