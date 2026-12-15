#pragma once

// 假的游戏内运行时（_netherlink）：同步 socket 客户端，在测试线程或独立线程中运行。
#include "netherlink/proto/frame.hpp"

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace nl::test {

// 假运行时：同步收发帧
class FakeRuntime {
public:
    explicit FakeRuntime(std::uint16_t port) : socket_(io_) {
        socket_.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
    }

    void send(const nlohmann::json& message) {
        const auto frame = nl::proto::encodeJsonFrame(message.dump()).value();
        asio::write(socket_, asio::buffer(frame));
    }

    void hello(const std::string& token) {
        send({{"jsonrpc", "2.0"}, {"method", "runtime.hello"}, {"params", {{"token", token}, {"version", 1}}}});
    }

    // 读取下一条消息；对端关闭时返回空
    std::optional<nlohmann::json> receive() {
        while (pending_.empty()) {
            std::array<std::uint8_t, 4096> buffer{};
            asio::error_code               error;
            const auto                     read = socket_.read_some(asio::buffer(buffer), error);
            if (error) {
                return std::nullopt;
            }
            if (!decoder_.push(std::span<const std::uint8_t>(buffer.data(), read), pending_)) {
                return std::nullopt;
            }
        }
        auto text = pending_.front();
        pending_.erase(pending_.begin());
        return nlohmann::json::parse(text);
    }

    void close() {
        asio::error_code ignored;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        socket_.close(ignored);
    }

private:
    asio::io_context            io_;
    asio::ip::tcp::socket       socket_;
    nl::proto::JsonFrameDecoder decoder_;
    std::vector<std::string>    pending_;
};

} // namespace nl::test
