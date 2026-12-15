// RuntimeHub 单元测试：用一个假的游戏内运行时（同步 socket 客户端，在独立线程中运行）验证
// 令牌握手、请求/响应、运行时错误、超时、断线、会话替换。
#include "netherlink/agent/runtime_hub.hpp"
#include "netherlink/proto/frame.hpp"
#include "netherlink/proto/jsonrpc.hpp"
#include "test_support.hpp"

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <optional>
#include <thread>

namespace {

using json = nlohmann::json;
using tcp  = asio::ip::tcp;
using namespace std::chrono_literals;

// 在独立线程上运行 hub 的 io_context；测试线程通过 post + future 与之交互。
class HubHarness {
public:
    HubHarness() : work_(asio::make_work_guard(io_)) {
        hub_ = nl::agent::RuntimeHub::create(io_, {"127.0.0.1", 0, 500ms});
        port_ = call([this] { return hub_->start().value(); });
        thread_ = std::thread([this] { io_.run(); });
    }

    ~HubHarness() {
        call([this] {
            hub_->stop();
            return 0;
        });
        work_.reset();
        io_.stop();
        thread_.join();
    }

    template <class F>
    auto call(F function) {
        using R = decltype(function());
        std::promise<R> promise;
        auto            future = promise.get_future();
        asio::post(io_, [&] { promise.set_value(function()); });
        if (!thread_.joinable()) {
            io_.restart();
            io_.run_one(); // 构造期间线程尚未启动
        }
        return future.get();
    }

    std::future<nl::Result<json>> request(std::string method, json params, std::chrono::milliseconds timeout) {
        auto promise = std::make_shared<std::promise<nl::Result<json>>>();
        auto future  = promise->get_future();
        asio::post(io_, [this, method = std::move(method), params = std::move(params), timeout, promise] {
            hub_->request(method, params, timeout, [promise](nl::Result<json> result) {
                promise->set_value(std::move(result));
            });
        });
        return future;
    }

    std::uint16_t port() const { return port_; }
    std::string   openSession() { return call([this] { return hub_->openSession(); }); }
    json          status() { return call([this] { return hub_->status(); }); }

private:
    asio::io_context                                             io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::shared_ptr<nl::agent::RuntimeHub>                      hub_;
    std::uint16_t                                               port_ = 0;
    std::thread                                                 thread_;
};

// 假运行时：同步收发帧
class FakeRuntime {
public:
    explicit FakeRuntime(std::uint16_t port) : socket_(io_) {
        socket_.connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
    }

    void send(const json& message) {
        const auto frame = nl::proto::encodeJsonFrame(message.dump()).value();
        asio::write(socket_, asio::buffer(frame));
    }

    void hello(const std::string& token) {
        send({{"jsonrpc", "2.0"}, {"method", "runtime.hello"}, {"params", {{"token", token}, {"version", 1}}}});
    }

    // 读取下一条消息；对端关闭时返回空
    std::optional<json> receive() {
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
        return json::parse(text);
    }

    void close() {
        asio::error_code ignored;
        socket_.shutdown(tcp::socket::shutdown_both, ignored);
        socket_.close(ignored);
    }

private:
    asio::io_context            io_;
    tcp::socket                 socket_;
    nl::proto::JsonFrameDecoder decoder_;
    std::vector<std::string>    pending_;
};

// 等待 hub 看到已认证连接
bool waitConnected(HubHarness& hub, const bool expected = true) {
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (hub.status().value("connected", !expected) == expected) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

void notConnectedFailsFast() {
    HubHarness hub;
    auto       result = hub.request("py.exec", {{"side", "client"}, {"code", "1"}}, 1000ms).get();
    CHECK(!result.ok());
    CHECK(result.error().code == nl::ErrorCode::game_not_running);
}

void execRoundTrip() {
    HubHarness hub;
    const auto token = hub.openSession();
    CHECK(token.size() == 32);

    FakeRuntime runtime(hub.port());
    runtime.hello(token);
    CHECK(waitConnected(hub));
    CHECK(!hub.status()["hello"].contains("token")); // 状态里不暴露令牌

    auto future  = hub.request("py.exec", {{"side", "client"}, {"code", "1 + 1"}}, 2000ms);
    auto request = runtime.receive();
    CHECK(request.has_value());
    CHECK((*request)["method"] == "py.exec");
    CHECK((*request)["params"]["code"] == "1 + 1");
    runtime.send({{"jsonrpc", "2.0"}, {"id", (*request)["id"]}, {"result", {{"ok", true}, {"value", 2}}}});

    auto result = future.get();
    CHECK(result.ok());
    CHECK(result.value()["value"] == 2);

    // 运行时返回 JSON-RPC 错误
    auto errorFuture = hub.request("py.exec", {{"side", "server"}, {"code", "1"}}, 2000ms);
    auto errorRequest = runtime.receive();
    runtime.send({{"jsonrpc", "2.0"},
                  {"id", (*errorRequest)["id"]},
                  {"error", {{"code", -32000}, {"message", "no world"}, {"data", {{"code", "game_world_not_ready"}}}}}});
    auto errorResult = errorFuture.get();
    CHECK(!errorResult.ok());
    CHECK(errorResult.error().code == nl::ErrorCode::game_world_not_ready);
}

void wrongTokenRejected() {
    HubHarness hub;
    hub.openSession();
    FakeRuntime runtime(hub.port());
    runtime.hello("not-the-token");
    CHECK(!runtime.receive().has_value()); // hub 关闭连接
    CHECK(hub.status()["rejected_connections"] == 1);
    CHECK(hub.status()["connected"] == false);
}

void silentClientTimesOut() {
    HubHarness hub;
    hub.openSession();
    FakeRuntime runtime(hub.port()); // 不发 hello
    CHECK(!runtime.receive().has_value()); // 500ms 后被关闭
}

void requestTimeout() {
    HubHarness hub;
    const auto  token = hub.openSession();
    FakeRuntime runtime(hub.port());
    runtime.hello(token);
    CHECK(waitConnected(hub));
    auto result = hub.request("py.exec", {{"side", "client"}, {"code", "while True: pass"}}, 100ms).get();
    CHECK(!result.ok());
    CHECK(result.error().code == nl::ErrorCode::timeout);
    CHECK(hub.status()["pending"] == 0);
}

void disconnectFailsPending() {
    HubHarness hub;
    const auto  token = hub.openSession();
    FakeRuntime runtime(hub.port());
    runtime.hello(token);
    CHECK(waitConnected(hub));
    auto future = hub.request("py.exec", {{"side", "client"}, {"code", "x"}}, 5000ms);
    CHECK(runtime.receive().has_value());
    runtime.close();
    auto result = future.get();
    CHECK(!result.ok());
    CHECK(result.error().code == nl::ErrorCode::game_not_running);
    CHECK(waitConnected(hub, false));
}

void newSessionReplacesConnection() {
    HubHarness hub;
    const auto  first = hub.openSession();
    FakeRuntime oldRuntime(hub.port());
    oldRuntime.hello(first);
    CHECK(waitConnected(hub));

    const auto second = hub.openSession(); // 例如重新启动了游戏
    CHECK(second != first);
    CHECK(!oldRuntime.receive().has_value()); // 旧连接被关闭
    CHECK(waitConnected(hub, false));

    FakeRuntime newRuntime(hub.port());
    newRuntime.hello(first); // 旧令牌不再有效
    CHECK(!newRuntime.receive().has_value());

    FakeRuntime current(hub.port());
    current.hello(second);
    CHECK(waitConnected(hub));
    CHECK(hub.status()["sessions"] == 2);
}

} // namespace

int main() {
    notConnectedFailsFast();
    execRoundTrip();
    wrongTokenRejected();
    silentClientTimesOut();
    requestTimeout();
    disconnectFailsPending();
    newSessionReplacesConnection();
    return nl::test::finish("runtime_hub_tests");
}
