// nl_spike_runtime_server：游戏内运行时（_netherlink）的测试对端，用于验证结构化代码执行。
// 监听 127.0.0.1:<port>，等待运行时连接并校验 hello 令牌，然后按命令文件逐条发送请求，
// 每条结果以一行 JSON 打印到 stdout。运行时断线重连时会自动接受新连接（用于验证世界切换后模块存活）。
//
// 命令文件（每行一条，# 开头为注释；代码中的 \n 表示换行）：
//   client <code>      在客户端执行
//   server <code>      在服务端执行
//   ping               查询运行时状态
//   wait_world <sec>   每秒 ping 一次，直到 in_world 为 true
//   wait_menu <sec>    每秒 ping 一次，直到 in_world 为 false
//   sleep <sec>

#include "netherlink/proto/frame.hpp"
#include "netherlink/proto/jsonrpc.hpp"

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using json  = nlohmann::json;
using tcp   = asio::ip::tcp;
using Clock = std::chrono::steady_clock;

struct Options {
    std::uint16_t port = 47600;
    std::string   token;
    std::string   commands;
    int           timeoutMs = 20000;
};

void emit(json line) {
    std::cout << line.dump(-1, ' ', false, json::error_handler_t::replace) << std::endl;
}

class Connection {
public:
    Connection(asio::io_context& io, tcp::acceptor& acceptor, std::string token)
        : io_(io), acceptor_(acceptor), token_(std::move(token)) {}

    // 接受连接并完成 hello 校验；失败的连接直接关闭并继续等待。
    void accept() {
        while (true) {
            socket_.emplace(io_);
            acceptor_.accept(*socket_);
            socket_->set_option(tcp::no_delay(true));
            decoder_ = nl::proto::JsonFrameDecoder{};
            pending_.clear();
            const auto hello = readMessage(10000);
            if (!hello) {
                emit({{"event", "hello_timeout"}});
                continue;
            }
            const auto* note = std::get_if<nl::proto::RpcNotification>(&*hello);
            if (note == nullptr || note->method != "runtime.hello" || note->params.value("token", "") != token_) {
                emit({{"event", "hello_rejected"}, {"message", nl::proto::toJson(*hello)}});
                continue;
            }
            emit({{"event", "hello"}, {"params", note->params}});
            return;
        }
    }

    // 发送请求并等待对应响应；连接断开时重新接受连接后重发一次。
    json request(const std::string& method, json params, const int timeoutMs) {
        for (int round = 0; round < 2; ++round) {
            const std::int64_t id = nextId_++;
            const auto text = nl::proto::serialize(nl::proto::RpcRequest{id, method, params});
            const auto frame = nl::proto::encodeJsonFrame(text).value();
            asio::error_code error;
            asio::write(*socket_, asio::buffer(frame), error);
            if (error) {
                emit({{"event", "disconnected"}, {"error", error.message()}});
                accept();
                continue;
            }
            const auto started = Clock::now();
            while (true) {
                const auto remaining = timeoutMs - static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                         Clock::now() - started)
                                                                         .count());
                if (remaining <= 0) {
                    return json{{"timeout", true}};
                }
                auto message = readMessage(remaining);
                if (!message) {
                    if (disconnected_) {
                        emit({{"event", "disconnected"}});
                        accept();
                        break; // 重发
                    }
                    return json{{"timeout", true}};
                }
                if (const auto* response = std::get_if<nl::proto::RpcResponse>(&*message);
                    response != nullptr && std::holds_alternative<std::int64_t>(response->id)
                    && std::get<std::int64_t>(response->id) == id) {
                    json out = nl::proto::toJson(*message);
                    out["elapsed_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
                    return out;
                }
                emit({{"event", "unexpected"}, {"message", nl::proto::toJson(*message)}});
            }
        }
        return json{{"error", "connection lost twice"}};
    }

private:
    std::optional<nl::proto::RpcMessage> readMessage(const int timeoutMs) {
        disconnected_ = false;
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        while (true) {
            if (!pending_.empty()) {
                const std::string text = pending_.front();
                pending_.erase(pending_.begin());
                auto parsed = nl::proto::parseRpcMessage(text);
                if (parsed) {
                    return std::move(parsed).value();
                }
                emit({{"event", "bad_message"}, {"error", parsed.error().message}});
                continue;
            }
            if (Clock::now() >= deadline) {
                return std::nullopt;
            }
            // 用 available + 短暂休眠实现带超时的读取，避免平台相关的 SO_RCVTIMEO 行为差异
            asio::error_code error;
            const auto available = socket_->available(error);
            if (error) {
                disconnected_ = true;
                return std::nullopt;
            }
            if (available == 0) {
                // available 为 0 时探测对端是否已关闭
                socket_->non_blocking(true);
                std::uint8_t probe[1];
                const auto peeked = socket_->receive(asio::buffer(probe), tcp::socket::message_peek, error);
                socket_->non_blocking(false);
                if ((!error && peeked == 0) || (error && error != asio::error::would_block)) {
                    disconnected_ = true;
                    return std::nullopt;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            std::vector<std::uint8_t> buffer(available);
            const auto read = socket_->read_some(asio::buffer(buffer), error);
            if (error) {
                disconnected_ = true;
                return std::nullopt;
            }
            buffer.resize(read);
            if (auto pushed = decoder_.push(buffer, pending_); !pushed) {
                emit({{"event", "frame_error"}, {"error", pushed.error().message}});
                disconnected_ = true;
                return std::nullopt;
            }
        }
    }

    asio::io_context&          io_;
    tcp::acceptor&             acceptor_;
    std::string                token_;
    std::optional<tcp::socket> socket_;
    nl::proto::JsonFrameDecoder decoder_;
    std::vector<std::string>   pending_;
    std::int64_t               nextId_ = 1;
    bool                       disconnected_ = false;
};

std::string unescape(const std::string& text) {
    std::string out;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == '\\' && index + 1 < text.size() && text[index + 1] == 'n') {
            out.push_back('\n');
            ++index;
        } else {
            out.push_back(text[index]);
        }
    }
    return out;
}

bool waitWorld(Connection& connection, const int seconds, const bool wantInWorld) {
    for (int elapsed = 0; elapsed < seconds; ++elapsed) {
        const auto reply = connection.request("runtime.ping", json::object(), 5000);
        if (reply.contains("result") && reply["result"].value("in_world", !wantInWorld) == wantInWorld) {
            emit({{"event", wantInWorld ? "in_world" : "in_menu"}, {"after_s", elapsed}});
            return true;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    emit({{"event", "wait_timeout"}, {"want_in_world", wantInWorld}});
    return false;
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    for (int index = 1; index + 1 < argc; index += 2) {
        const std::string key = argv[index];
        const std::string value = argv[index + 1];
        if (key == "--port") {
            options.port = static_cast<std::uint16_t>(std::stoi(value));
        } else if (key == "--token") {
            options.token = value;
        } else if (key == "--commands") {
            options.commands = value;
        } else if (key == "--timeout-ms") {
            options.timeoutMs = std::stoi(value);
        }
    }
    if (options.token.empty() || options.commands.empty()) {
        std::cerr << "usage: nl_spike_runtime_server --token <token> --commands <file> [--port 47600] [--timeout-ms 20000]\n";
        return 2;
    }
    std::ifstream file(options.commands);
    if (!file) {
        std::cerr << "cannot open " << options.commands << '\n';
        return 2;
    }

    asio::io_context io;
    tcp::acceptor    acceptor(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), options.port));
    emit({{"event", "listening"}, {"port", options.port}});
    Connection connection(io, acceptor, options.token);
    connection.accept();

    int failures = 0;
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto space = line.find(' ');
        const std::string verb = line.substr(0, space);
        const std::string rest = space == std::string::npos ? "" : line.substr(space + 1);
        if (verb == "sleep") {
            std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(std::stod(rest) * 1000)));
        } else if (verb == "wait_world" || verb == "wait_menu") {
            failures += waitWorld(connection, std::stoi(rest), verb == "wait_world") ? 0 : 1;
        } else if (verb == "ping") {
            emit({{"cmd", line}, {"response", connection.request("runtime.ping", json::object(), options.timeoutMs)}});
        } else if (verb == "client" || verb == "server") {
            const auto response = connection.request(
                "py.exec", json{{"side", verb}, {"code", unescape(rest)}}, options.timeoutMs
            );
            failures += response.contains("timeout") ? 1 : 0;
            emit({{"cmd", line}, {"response", response}});
        } else {
            emit({{"event", "unknown_command"}, {"line", line}});
        }
    }
    emit({{"event", "done"}, {"failures", failures}});
    return failures == 0 ? 0 : 1;
}
