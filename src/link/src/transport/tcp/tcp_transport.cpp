#include "netherlink/link/tcp_transport.hpp"

#include <asio.hpp>

#include <string>
#include <utility>

namespace nl::link {

namespace {

using tcp = asio::ip::tcp;

std::string formatAddress(const tcp::endpoint& endpoint) {
    const auto address = endpoint.address();
    const auto port    = std::to_string(endpoint.port());
    return address.is_v6() ? "[" + address.to_string() + "]:" + port : address.to_string() + ":" + port;
}

class TcpStream final : public IByteStream {
public:
    explicit TcpStream(tcp::socket socket) : socket_(std::move(socket)) {
        asio::error_code ignored;
        socket_.set_option(tcp::no_delay(true), ignored);
        socket_.set_option(asio::socket_base::keep_alive(true), ignored);
        info_.kind = "tcp";
        if (const auto local = socket_.local_endpoint(ignored); !ignored) {
            info_.localAddress = formatAddress(local);
        }
        if (const auto remote = socket_.remote_endpoint(ignored); !ignored) {
            info_.remoteAddress = formatAddress(remote);
        }
    }

    ~TcpStream() override { close(); }

    void asyncReadSome(const std::span<std::byte> buffer, IoHandler handler) override {
        socket_.async_read_some(
            asio::buffer(buffer.data(), buffer.size()),
            [handler = std::move(handler)](const asio::error_code& error, const std::size_t size) { handler(error, size); }
        );
    }

    void asyncWrite(const std::span<const std::byte> buffer, IoHandler handler) override {
        asio::async_write(
            socket_, asio::buffer(buffer.data(), buffer.size()),
            [handler = std::move(handler)](const asio::error_code& error, const std::size_t size) { handler(error, size); }
        );
    }

    void close() noexcept override {
        asio::error_code ignored;
        if (socket_.is_open()) {
            socket_.shutdown(tcp::socket::shutdown_both, ignored);
            socket_.close(ignored);
        }
    }

    [[nodiscard]] TransportInfo info() const override { return info_; }

private:
    tcp::socket   socket_;
    TransportInfo info_;
};

// 一次拨号的全部状态。解析、连接与超时定时器共享它，谁先结束谁回调，之后的结果被忽略。
struct DialState : std::enable_shared_from_this<DialState> {
    DialState(asio::io_context& io, StreamHandler handler)
        : resolver(io), socket(io), timer(io), handler(std::move(handler)) {}

    void finish(Result<std::unique_ptr<IByteStream>> result) {
        if (done) {
            return;
        }
        done = true;
        timer.cancel();
        resolver.cancel();
        auto callback = std::move(handler);
        callback(std::move(result));
    }

    tcp::resolver      resolver;
    tcp::socket        socket;
    asio::steady_timer timer;
    StreamHandler      handler;
    std::string        target;
    bool               done = false;
};

// 监听状态独立于 transport 对象：accept 回调持有它，transport 先析构也不会悬空。
struct ListenState {
    explicit ListenState(asio::io_context& io) : acceptor(io), retry(io) {}

    tcp::acceptor      acceptor;
    asio::steady_timer retry;
    StreamHandler      handler;
    bool               stopped = false;
};

void acceptNext(const std::shared_ptr<ListenState>& state) {
    state->acceptor.async_accept([state](const asio::error_code& error, tcp::socket socket) {
        if (state->stopped || error == asio::error::operation_aborted) {
            return;
        }
        if (error) {
            // 例如文件描述符耗尽：稍后再试，避免空转
            state->retry.expires_after(std::chrono::milliseconds(200));
            state->retry.async_wait([state](const asio::error_code& waitError) {
                if (!waitError && !state->stopped) {
                    acceptNext(state);
                }
            });
            return;
        }
        state->handler(std::unique_ptr<IByteStream>(std::make_unique<TcpStream>(std::move(socket))));
        if (!state->stopped) {
            acceptNext(state);
        }
    });
}

class TcpTransport final : public ITransport {
public:
    TcpTransport(asio::io_context& io, TcpTransportOptions options) : io_(io), options_(options) {}

    ~TcpTransport() override { stopListening(); }

    [[nodiscard]] std::string_view name() const noexcept override { return "tcp"; }

    [[nodiscard]] bool accepts(const Endpoint& endpoint) const noexcept override {
        return endpoint.scheme == EndpointScheme::tcp;
    }

    void asyncDial(const Endpoint& endpoint, StreamHandler handler) override {
        if (!accepts(endpoint) || endpoint.port == 0) {
            handler(makeError(ErrorCode::invalid_argument, "TCP transport cannot dial " + toUri(endpoint)));
            return;
        }
        auto state    = std::make_shared<DialState>(io_, std::move(handler));
        state->target = toUri(endpoint);

        state->timer.expires_after(options_.dialTimeout);
        state->timer.async_wait([state](const asio::error_code& error) {
            if (error || state->done) {
                return;
            }
            asio::error_code ignored;
            state->socket.close(ignored);
            auto timedOut      = makeError(ErrorCode::timeout, "Timed out connecting to " + state->target);
            timedOut.retryable = true;
            state->finish(std::move(timedOut));
        });

        state->resolver.async_resolve(
            endpoint.host, std::to_string(endpoint.port),
            [state](const asio::error_code& error, const tcp::resolver::results_type& results) {
                if (state->done) {
                    return;
                }
                if (error) {
                    state->finish(makeError(
                        ErrorCode::device_offline, "Cannot resolve " + state->target + ": " + error.message()
                    ));
                    return;
                }
                asio::async_connect(state->socket, results, [state](const asio::error_code& connectError, const tcp::endpoint&) {
                    if (state->done) {
                        return;
                    }
                    if (connectError) {
                        auto failed      = makeError(
                            ErrorCode::device_offline,
                            "Cannot connect to " + state->target + ": " + connectError.message(),
                            "Check that both ends are on the same network and the listener is running"
                        );
                        failed.retryable = true;
                        state->finish(std::move(failed));
                        return;
                    }
                    state->finish(std::unique_ptr<IByteStream>(std::make_unique<TcpStream>(std::move(state->socket))));
                });
            }
        );
    }

    [[nodiscard]] Result<Endpoint> listen(const Endpoint& endpoint, StreamHandler handler) override {
        if (!accepts(endpoint)) {
            return makeError(ErrorCode::invalid_argument, "TCP transport cannot listen on " + toUri(endpoint));
        }
        if (listening_) {
            return makeError(ErrorCode::invalid_argument, "TCP transport is already listening");
        }
        asio::error_code error;
        const auto       address = asio::ip::make_address(endpoint.host, error);
        if (error) {
            return makeError(
                ErrorCode::invalid_argument, "Listen address must be an IP literal: '" + endpoint.host + "'",
                "Use 0.0.0.0 for every interface or 127.0.0.1 for this machine only"
            );
        }
        auto state     = std::make_shared<ListenState>(io_);
        state->handler = std::move(handler);
        const tcp::endpoint local(address, endpoint.port);
        state->acceptor.open(local.protocol(), error);
#if !defined(_WIN32) && !defined(__ANDROID__)
        // POSIX: a restarted daemon must bind the same port while old connections are in TIME_WAIT.
        if (!error) {
            state->acceptor.set_option(tcp::acceptor::reuse_address(true), error);
        }
#endif
        if (!error) {
            state->acceptor.bind(local, error);
        }
        if (!error) {
            state->acceptor.listen(asio::socket_base::max_listen_connections, error);
        }
        if (error) {
            return makeError(
                ErrorCode::transport_not_available, "Cannot listen on " + toUri(endpoint) + ": " + error.message(),
                "Another program may already use this port"
            );
        }
        Endpoint actual = endpoint;
        actual.port     = state->acceptor.local_endpoint(error).port();
        listening_      = state;
        acceptNext(state);
        return actual;
    }

    void stopListening() noexcept override {
        if (!listening_) {
            return;
        }
        listening_->stopped = true;
        asio::error_code ignored;
        listening_->acceptor.close(ignored);
        listening_->retry.cancel();
        listening_.reset();
    }

private:
    asio::io_context&            io_;
    TcpTransportOptions          options_;
    std::shared_ptr<ListenState> listening_;
};

} // namespace

std::unique_ptr<ITransport> makeTcpTransport(asio::io_context& io, TcpTransportOptions options) {
    return std::make_unique<TcpTransport>(io, options);
}

} // namespace nl::link
