// nlk daemon 的集成测试：真实的 daemon（DeviceHub + 控制通道）+ 用 PcLink 扮演的已配对手机。
// 手机侧的 agent 方法由测试提供（game.launch 之后按时间推送 agent.state），覆盖 device.wait / device.call /
// logs.wait / 超时带回当前状态 / 游戏中途退出时立即失败 / daemon.stop。

#include "netherlink/agent/pc_link.hpp"
#include "netherlink/host/control.hpp"
#include "netherlink/host/daemon.hpp"
#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/transport_registry.hpp"
#include "daemon_harness.hpp"
#include "test_support.hpp"

#include <asio.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>

namespace {

using nl::test::DaemonFixture;
using nl::test::IoThread;
using json = nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using nl::ErrorCode;

// 一台"手机"：已配对（令牌写在 trusted.json），收到 game.launch 后按脚本推送状态。
class FakePhone {
public:
    FakePhone(
        const nl::link::Endpoint& pc, std::string script, std::string token = "phone-token",
        std::string deviceId = "phone0000000000001", std::string deviceName = "Test Phone",
        const std::chrono::milliseconds statusDelay = 0ms
    )
        : script_(std::move(script)) {
        registry_ = std::make_unique<nl::link::TransportRegistry>(nl::link::makeDefaultTransportRegistry(io_.io()));
        auto methods = std::make_shared<nl::link::RpcMethodTable>();
        (*methods)["agent.status"] = [this, statusDelay](const json&, const nl::link::RpcReply& reply) {
            if (statusDelay.count() > 0) {
                after(statusDelay, [this, reply] { reply(json{{"state", state_}}); });
                return;
            }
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
        options.endpoints  = {pc};
        options.token      = std::move(token);
        options.deviceId   = std::move(deviceId);
        options.deviceName = std::move(deviceName);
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

    std::optional<std::string> takeIssuedToken() {
        return io_.call([this] { return link_->takeIssuedToken(); });
    }

    json status() {
        return io_.call([this] { return link_->status(); });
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
    options.listen  = nl::test::loopbackAnyPort();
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
    // 配对窗口开着时就等手机来配对；关闭窗口后 wait 立即返回，不空等到超时
    const auto pending = nl::host::controlCall(info.port, info.token, "device.wait", {{"state", "device"}, {"timeout_ms", 300}}, 5s);
    CHECK(!pending.ok && pending.failure.error.code == ErrorCode::timeout);

    std::thread canceller([&] {
        std::this_thread::sleep_for(120ms);
        (void)nl::host::controlCall(info.port, info.token, "pair.cancel", json::object(), 5s);
    });
    const auto started = std::chrono::steady_clock::now();
    const auto cancelledWait =
        nl::host::controlCall(info.port, info.token, "device.wait", {{"state", "device"}, {"timeout_ms", 5000}}, 6s);
    canceller.join();
    CHECK(!cancelledWait.ok && cancelledWait.failure.error.code == ErrorCode::needs_user_action);
    CHECK(std::chrono::steady_clock::now() - started < 3s);

    const auto stop = nl::host::controlCall(info.port, info.token, "daemon.stop", json::object(), 5s);
    CHECK(stop.ok);
    thread.join(); // daemon.stop 让 run 返回
    CHECK(!nl::host::readDaemonInfo(home).has_value());
    fs::remove_all(home, ignored);
}

void pairWaitTracksEachPairingSession() {
    DaemonFixture fixture;
    // 已经有一台手机在线时，pair.wait 仍要等新打开的这次配对完成，而不是直接返回旧手机
    FakePhone first(fixture.endpoint, "idle");
    CHECK(fixture.call("device.wait", {{"state", "device"}, {"timeout_ms", 5000}}).ok);

    const auto opened = fixture.call("pair.open", json::object());
    CHECK(opened.ok && opened.result.value("pairing_id", std::uint64_t{0}) > 0);
    const auto code      = opened.result.value("code", "");
    const auto pairingId = opened.result.value("pairing_id", std::uint64_t{0});

    const auto timedOut = fixture.call("pair.wait", {{"pairing_id", pairingId}, {"timeout_ms", 150}}, 3s);
    CHECK(!timedOut.ok && timedOut.failure.error.code == ErrorCode::timeout);

    std::unique_ptr<FakePhone> second;
    std::thread joiner([&] {
        std::this_thread::sleep_for(120ms);
        second = std::make_unique<FakePhone>(fixture.endpoint, "idle", code, "phone0000000000002", "Second Phone", 80ms);
    });
    const auto paired = fixture.call("pair.wait", {{"pairing_id", pairingId}, {"timeout_ms", 5000}}, 6s);
    joiner.join();
    CHECK(paired.ok && paired.result.value("paired", false));
    CHECK(paired.ok && paired.result["device"].value("id", "") == "phone0000000000002");
    // pair.wait 返回时手机必须已经收到长期 token（由 agent.status 往返确认）
    const auto issued = second->takeIssuedToken();
    CHECK(issued.has_value() && !issued->empty());

    // 取消窗口时，pair.wait 立即以 needs_user_action 结束
    const auto secondOpen = fixture.call("pair.open", json::object());
    CHECK(secondOpen.ok);
    const auto secondId = secondOpen.result.value("pairing_id", std::uint64_t{0});
    // 重开新配对后，历史会话 pairingId 的结果仍可通过 pair.wait 重放，不丢失快速完成
    const auto replayed = fixture.call("pair.wait", {{"pairing_id", pairingId}, {"timeout_ms", 500}}, 3s);
    CHECK(replayed.ok && replayed.result.value("paired", false));
    CHECK(replayed.ok && replayed.result["device"].value("id", "") == "phone0000000000002");

    std::thread cancelSecond([&] {
        std::this_thread::sleep_for(100ms);
        (void)fixture.call("pair.cancel", json::object());
    });
    const auto cancelled = fixture.call("pair.wait", {{"pairing_id", secondId}, {"timeout_ms", 5000}}, 6s);
    cancelSecond.join();
    CHECK(!cancelled.ok && cancelled.failure.error.code == ErrorCode::needs_user_action);

    // 连续输错 5 次 6 位配对码：pair.wait 以 too_many_attempts 结束
    const auto thirdOpen = fixture.call("pair.open", json::object());
    CHECK(thirdOpen.ok);
    const auto thirdId  = thirdOpen.result.value("pairing_id", std::uint64_t{0});
    const auto wrongCode = thirdOpen.result.value("code", "") == "000000" ? std::string("999999") : std::string("000000");
    std::thread wrongAttempts([&] {
        std::this_thread::sleep_for(80ms);
        for (int attempt = 0; attempt < 5; ++attempt) {
            FakePhone wrong(fixture.endpoint, "idle", wrongCode, "badphone000000000" + std::to_string(attempt), "Wrong");
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (std::chrono::steady_clock::now() < deadline && wrong.status().value("state", "") != "rejected") {
                std::this_thread::sleep_for(15ms);
            }
        }
    });
    const auto locked = fixture.call("pair.wait", {{"pairing_id", thirdId}, {"timeout_ms", 5000}}, 6s);
    wrongAttempts.join();
    CHECK(!locked.ok && locked.failure.error.code == ErrorCode::needs_user_action);
    CHECK(locked.failure.error.message.find("Too many wrong pairing codes") != std::string::npos);
}

void reopenPairingPreservesDeviceWaitAndRequireUsbSkipsWindow() {
    const auto home = fs::temp_directory_path() / "nlk-daemon-test-reopen";
    std::error_code ignored;
    fs::remove_all(home, ignored);
    std::atomic<int> openedCount{0};
    nl::host::DaemonOptions options;
    options.home            = home;
    options.listen          = nl::test::loopbackAnyPort();
    options.version         = "test";
    options.onPairingOpened = [&openedCount](const json&) { ++openedCount; };
    auto daemon = nl::host::Daemon::create(options);
    CHECK(daemon->start().ok());
    std::thread thread([&] { daemon->run(); });
    const auto  info   = daemon->info();
    const auto  status = nl::host::controlCall(info.port, info.token, "daemon.status", json::object(), 5s);
    const auto  ep     = nl::link::parseEndpoint(status.result.value("listen", "")).value();

    // require_usb 且缺少 adb：绝不打开配对窗口，也不返回有效 code/uri
    const auto missingAdb = nl::host::controlCall(
        info.port, info.token, "pair.open",
        {{"usb", true}, {"require_usb", true}, {"adb", "no_such_adb_for_tests"}}, 5s
    );
    CHECK(missingAdb.ok);
    CHECK(missingAdb.result["usb"].value("adb_missing", false));
    CHECK(!missingAdb.result.contains("code"));
    CHECK(!missingAdb.result.contains("uri"));
    CHECK(openedCount.load() == 0);
    const auto afterMissing = nl::host::controlCall(info.port, info.token, "daemon.status", json::object(), 5s);
    CHECK(!afterMissing.result["hub"]["pairing"].value("open", true));

    // device.wait 等待首次配对期间再次调用 pair.open：旧 pair.wait 应被取消，但 device.wait 不应被过渡态误杀
    const auto first = nl::host::controlCall(info.port, info.token, "pair.open", json::object(), 5s);
    CHECK(first.ok && openedCount.load() == 1);
    const auto firstId = first.result.value("pairing_id", std::uint64_t{0});

    nl::host::ControlResponse oldPairWait;
    std::thread               oldWaiter([&] {
        oldPairWait = nl::host::controlCall(info.port, info.token, "pair.wait", {{"pairing_id", firstId}, {"timeout_ms", 5000}}, 6s);
    });
    std::unique_ptr<FakePhone> phone;
    std::thread                reopener([&] {
        std::this_thread::sleep_for(120ms);
        const auto second = nl::host::controlCall(info.port, info.token, "pair.open", json::object(), 5s);
        CHECK(second.ok && openedCount.load() == 2);
        std::this_thread::sleep_for(80ms);
        phone = std::make_unique<FakePhone>(ep, "idle", second.result.value("code", ""), "phone0000000000009", "Reopen Phone");
    });
    const auto waited = nl::host::controlCall(info.port, info.token, "device.wait", {{"state", "device"}, {"timeout_ms", 5000}}, 6s);
    reopener.join();
    oldWaiter.join();
    CHECK(waited.ok);
    CHECK(waited.ok && waited.result["device"].value("id", "") == "phone0000000000009");
    CHECK(!oldPairWait.ok && oldPairWait.failure.error.code == ErrorCode::needs_user_action);
    phone.reset();

    CHECK(nl::host::controlCall(info.port, info.token, "daemon.stop", json::object(), 5s).ok);
    thread.join();
    fs::remove_all(home, ignored);
}

void activityFollowsWithoutReplayingCalls() {
    DaemonFixture fixture;
    auto first = fixture.call("activity.wait", {{"after", 0}});
    CHECK(first.ok && first.result["events"].empty());
    const auto cursor = first.result.at("cursor");
    auto pending = std::async(std::launch::async, [&] {
        return fixture.call("activity.wait", {{"after", cursor}}, 2s);
    });
    CHECK(pending.wait_for(40ms) == std::future_status::timeout);
    json activity{{"id", "call-1"}, {"actor", "CLI"}, {"command", "exec"}, {"device", ""}, {"code", "private"}};
    CHECK(fixture.call("activity.record", activity).ok);
    auto started = pending.get();
    CHECK(started.ok && started.result["events"].size() == 1);
    CHECK(started.result.dump().find("private") == std::string::npos);
    activity["exit"] = 6;
    activity["ms"] = 12;
    CHECK(fixture.call("activity.record", activity).ok);
    auto delta = fixture.call("activity.wait", {{"after", started.result.at("cursor")}});
    CHECK(delta.ok && delta.result["events"].size() == 1);
    CHECK(delta.result["events"][0]["exit"] == 6);
    auto snapshot = fixture.call("activity.wait", {{"after", 0}});
    CHECK(snapshot.result["events"].size() == 2);
    CHECK(snapshot.result["events"][0]["id"] == snapshot.result["events"][1]["id"]);
    CHECK(!fixture.call("activity.record", {{"command", "bad"}}).ok);
    CHECK(!fixture.call("activity.wait", {{"after", "bad"}}).ok);
}

} // namespace

int main() {
    activityFollowsWithoutReplayingCalls();
    controlTokenIsRequired();
    launchWaitsForTheWorld();
    crashFailsTheWaitImmediately();
    logsWaitFindsTheLine();
    offlineAndUnpaired();
    unpairedNeedsTheUser();
    pairWaitTracksEachPairingSession();
    reopenPairingPreservesDeviceWaitAndRequireUsbSkipsWindow();
    return nl::test::finish("daemon_tests");
}
