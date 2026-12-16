// nlk daemon 的集成测试：真实的 daemon（DeviceHub + 控制通道）+ 用 PcLink 扮演的已配对手机。
// 手机侧的 agent 方法由测试提供（game.launch 之后按时间推送 agent.state），覆盖 device.wait / device.call /
// logs.wait / 超时带回当前状态 / 游戏中途退出时立即失败 / daemon.stop。

#include "netherlink/agent/pc_link.hpp"
#include "netherlink/host/control.hpp"
#include "netherlink/host/daemon.hpp"
#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/transport_registry.hpp"
#include "test_support.hpp"

#include <asio.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using nl::ErrorCode;

class IoThread {
public:
    IoThread() : work_(asio::make_work_guard(io_)), thread_([this] { io_.run(); }) {}
    ~IoThread() { stop(); }

    void stop() {
        if (thread_.joinable()) {
            work_.reset();
            io_.stop();
            thread_.join();
        }
    }

    asio::io_context& io() { return io_; }

    template <class F>
    auto call(F function) {
        std::promise<decltype(function())> promise;
        auto                               future = promise.get_future();
        asio::post(io_, [&] { promise.set_value(function()); });
        return future.get();
    }

private:
    asio::io_context                                           io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::thread                                                thread_;
};

// 一台"手机"：已配对（令牌写在 trusted.json），收到 game.launch 后按脚本推送状态。
class FakePhone {
public:
    FakePhone(const nl::link::Endpoint& pc, std::string script) : script_(std::move(script)) {
        registry_ = std::make_unique<nl::link::TransportRegistry>(nl::link::makeDefaultTransportRegistry(io_.io()));
        auto methods = std::make_shared<nl::link::RpcMethodTable>();
        (*methods)["agent.status"] = [this](const json&, const nl::link::RpcReply& reply) {
            reply(json{{"state", state_}});
        };
        (*methods)["game.launch"] = [this](const json& params, const nl::link::RpcReply& reply) {
            reply(json{{"ok", true}, {"session", "s-1"}, {"world_id", params.value("world", "test")}});
            publish({{"phase", "launching"}, {"session", "s-1"}, {"world_epoch", 0}});
            after(100ms, [this] { publish({{"phase", "loading"}, {"session", "s-1"}, {"world_epoch", 0}}); });
            if (script_ == "enters_world") {
                after(250ms, [this] { publish({{"phase", "in_world"}, {"session", "s-1"}, {"world_epoch", 1}}); });
            } else if (script_ == "crashes") {
                after(250ms, [this] {
                    publish({{"phase", "exited"}, {"session", "s-1"}, {"exit", {{"reason", "died"}, {"message", "signal 9"}}}});
                });
            }
        };
        (*methods)["logs"] = [](const json& params, const nl::link::RpcReply& reply) {
            const auto after = params.value("after", 0);
            json lines = json::array();
            for (int seq = after + 1; seq <= 5; ++seq) {
                lines.push_back({{"seq", seq}, {"text", seq == 4 ? "[NL_TEST] {\"ok\":true}" : "line " + std::to_string(seq)}});
            }
            reply(json{{"lines", lines}, {"next", 5}, {"last_seq", 5}});
        };
        nl::agent::PcLinkOptions options;
        options.endpoint   = pc;
        options.token      = "phone-token";
        options.deviceId   = "phone0000000000001";
        options.deviceName = "Test Phone";
        options.minBackoff = 100ms;
        link_ = nl::agent::PcLink::create(io_.io(), *registry_, options, methods);
        io_.call([this] {
            link_->start();
            return 0;
        });
    }

    ~FakePhone() {
        io_.call([this] {
            link_->stop();
            return 0;
        });
        io_.stop();
    }

private:
    void publish(json game) {
        state_ = {{"game", std::move(game)}};
        (void)link_->notify("agent.state", state_);
    }

    void after(std::chrono::milliseconds delay, std::function<void()> action) {
        auto timer = std::make_shared<asio::steady_timer>(io_.io(), delay);
        timer->async_wait([timer, action = std::move(action)](const asio::error_code& error) {
            if (!error) {
                action();
            }
        });
    }

    IoThread                                      io_;
    std::unique_ptr<nl::link::TransportRegistry> registry_;
    std::shared_ptr<nl::agent::PcLink>            link_;
    std::string                                   script_;
    json                                          state_ = {{"game", {{"phase", "none"}}}};
};

// 端口 0 由系统分配（解析器只接受 1..65535，所以直接构造）
nl::link::Endpoint loopbackAnyPort() {
    nl::link::Endpoint endpoint;
    endpoint.host = "127.0.0.1";
    endpoint.port = 0;
    return endpoint;
}

struct DaemonFixture {
    DaemonFixture() {
        home = fs::temp_directory_path() / ("nlk-daemon-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(home);
        std::ofstream(home / "trusted.json") << json::array({{{"token", "phone-token"}, {"device_id", "phone0000000000001"}, {"name", "Test Phone"}}}).dump();
        nl::host::DaemonOptions options;
        options.home    = home;
        options.listen  = loopbackAnyPort();
        options.version = "test";
        daemon          = nl::host::Daemon::create(options);
        const auto result = daemon->start();
        started         = result.ok();
        if (!started) {
            std::cerr << "daemon start failed: " << result.error().message << '\n';
        }
        thread          = std::thread([this] { daemon->run(); });
        info            = daemon->info();
        const auto status = call("daemon.status", json::object());
        if (!status.ok) {
            std::cerr << "daemon.status failed: " << status.failure.error.message << '\n';
        }
        auto parsed = nl::link::parseEndpoint(status.ok ? status.result.value("listen", "") : "nl+tcp://127.0.0.1:1");
        endpoint    = parsed ? parsed.value() : nl::link::Endpoint{};
    }

    ~DaemonFixture() {
        daemon->stopAsync();
        thread.join();
        std::error_code ignored;
        fs::remove_all(home, ignored);
    }

    nl::host::ControlResponse call(const std::string& method, const json& params, std::chrono::milliseconds timeout = 10s) {
        return nl::host::controlCall(info.port, info.token, method, params, timeout);
    }

    fs::path                           home;
    std::unique_ptr<nl::host::Daemon> daemon;
    bool                               started = false;
    std::thread                        thread;
    nl::host::DaemonInfo               info;
    nl::link::Endpoint                 endpoint;
};

void controlTokenIsRequired() {
    DaemonFixture fixture;
    CHECK(fixture.started);
    const auto bad = nl::host::controlCall(fixture.info.port, "wrong", "daemon.status", json::object(), 5s);
    CHECK(!bad.ok);
    CHECK(bad.failure.error.code == ErrorCode::daemon_unavailable);
    const auto unknown = fixture.call("no.such.method", json::object());
    CHECK(!unknown.ok && unknown.failure.error.code == ErrorCode::invalid_argument);
    CHECK(nl::host::readDaemonInfo(fixture.home).has_value());
}

void launchWaitsForTheWorld() {
    DaemonFixture fixture;
    FakePhone     phone(fixture.endpoint, "enters_world");

    const auto online = fixture.call("device.wait", {{"state", "device"}, {"timeout_ms", 5000}});
    CHECK(online.ok);
    CHECK(online.ok && online.result["device"].value("name", "") == "Test Phone");

    const auto launched = fixture.call("device.call", {{"method", "game.launch"}, {"params", {{"world", "w1"}}}, {"timeout_ms", 5000}});
    CHECK(launched.ok && launched.result.value("session", "") == "s-1");

    const auto world = fixture.call("device.wait", {{"state", "world"}, {"session", "s-1"}, {"timeout_ms", 5000}});
    CHECK(world.ok);
    CHECK(world.ok && world.result["state"]["game"].value("world_epoch", 0) == 1);

    // 已经在 epoch 1：要求 epoch > 1 时等到超时，失败里带着当前状态
    const auto reload = fixture.call("device.wait", {{"state", "world"}, {"after_epoch", 1}, {"timeout_ms", 300}});
    CHECK(!reload.ok && reload.failure.error.code == ErrorCode::timeout);
    CHECK(reload.failure.data.is_object() && reload.failure.data["state"]["game"].value("phase", "") == "in_world");

    const auto devices = fixture.call("devices", json::object());
    CHECK(devices.ok && devices.result["devices"].size() == 1);
    CHECK(devices.ok && devices.result["devices"][0]["game"].value("phase", "") == "in_world");
}

void crashFailsTheWaitImmediately() {
    DaemonFixture fixture;
    FakePhone     phone(fixture.endpoint, "crashes");
    CHECK(fixture.call("device.wait", {{"state", "device"}, {"timeout_ms", 5000}}).ok);
    CHECK(fixture.call("device.call", {{"method", "game.launch"}, {"params", json::object()}}).ok);
    const auto started = std::chrono::steady_clock::now();
    const auto world   = fixture.call("device.wait", {{"state", "world"}, {"session", "s-1"}, {"timeout_ms", 10000}});
    CHECK(!world.ok && world.failure.error.code == ErrorCode::game_not_running);
    CHECK(world.failure.error.message.find("died") != std::string::npos);
    CHECK(std::chrono::steady_clock::now() - started < 5s); // 不是等到超时才失败
}

void logsWaitFindsTheLine() {
    DaemonFixture fixture;
    FakePhone     phone(fixture.endpoint, "enters_world");
    CHECK(fixture.call("device.wait", {{"state", "device"}, {"timeout_ms", 5000}}).ok);
    const auto matched = fixture.call("logs.wait", {{"after", 0}, {"regex", R"(\[NL_TEST\])"}, {"timeout_ms", 3000}});
    CHECK(matched.ok && matched.result.value("matched", false));
    CHECK(matched.ok && matched.result["line"].value("seq", 0) == 4);

    const auto missing = fixture.call("logs.wait", {{"after", 0}, {"regex", "never"}, {"timeout_ms", 500}});
    CHECK(!missing.ok && missing.failure.error.code == ErrorCode::timeout);
    CHECK(missing.failure.data.value("next", 0) == 5);

    const auto bad = fixture.call("logs.wait", {{"regex", "("}});
    CHECK(!bad.ok && bad.failure.error.code == ErrorCode::invalid_argument);
}

void offlineAndUnpaired() {
    DaemonFixture fixture;
    // 已配对但不在线：链路不可用，给出接着等的命令
    const auto offline = fixture.call("device.call", {{"method", "agent.status"}});
    CHECK(!offline.ok && offline.failure.error.code == ErrorCode::device_offline);
    CHECK(offline.failure.then.find("nlk wait device") == 0);

    fs::remove(fixture.home / "trusted.json");
}

void unpairedNeedsTheUser() {
    const auto home = fs::temp_directory_path() / "nlk-daemon-test-unpaired";
    std::error_code ignored;
    fs::remove_all(home, ignored);
    nl::host::DaemonOptions options;
    options.home    = home;
    options.listen  = loopbackAnyPort();
    options.version = "test";
    auto daemon = nl::host::Daemon::create(options);
    CHECK(daemon->start().ok());
    std::thread thread([&] { daemon->run(); });
    const auto info     = daemon->info();
    const auto response = nl::host::controlCall(info.port, info.token, "device.call", {{"method", "agent.status"}}, 5s);
    CHECK(!response.ok && response.failure.error.code == ErrorCode::needs_user_action);
    CHECK(response.failure.then == "nlk pair");
    CHECK(!response.failure.userSteps.empty());

    // 没有配对过的手机时，等设备上线立即要求用户介入，而不是空等到超时
    const auto waited = nl::host::controlCall(info.port, info.token, "device.wait", {{"state", "device"}, {"timeout_ms", 5000}}, 5s);
    CHECK(!waited.ok && waited.failure.error.code == ErrorCode::needs_user_action);

    const auto pairing = nl::host::controlCall(info.port, info.token, "pair.open", json::object(), 5s);
    CHECK(pairing.ok && pairing.result.value("code", "").size() == 6);
    // 配对窗口开着时就等手机来配对
    const auto pending = nl::host::controlCall(info.port, info.token, "device.wait", {{"state", "device"}, {"timeout_ms", 300}}, 5s);
    CHECK(!pending.ok && pending.failure.error.code == ErrorCode::timeout);

    const auto stop = nl::host::controlCall(info.port, info.token, "daemon.stop", json::object(), 5s);
    CHECK(stop.ok);
    thread.join(); // daemon.stop 让 run 返回
    CHECK(!nl::host::readDaemonInfo(home).has_value());
    fs::remove_all(home, ignored);
}

} // namespace

int main() {
    controlTokenIsRequired();
    launchWaitsForTheWorld();
    crashFailsTheWaitImmediately();
    logsWaitFindsTheLine();
    offlineAndUnpaired();
    unpairedNeedsTheUser();
    return nl::test::finish("daemon_tests");
}
