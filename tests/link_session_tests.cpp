// 链路端到端测试（不需要真机）：PC 侧 DeviceHub 与设备侧 PcLink 在各自的 io 线程上，经本机 TCP 互连。
// 覆盖 RpcPeer 语义、握手（令牌、协议版本）、请求转发、断线重连、设备替换，
// 以及完整链：DeviceHub → PcLink → game.exec → RuntimeHub → 假运行时。
#include "fake_runtime.hpp"
#include "netherlink/agent/game_methods.hpp"
#include "netherlink/agent/pc_link.hpp"
#include "netherlink/agent/runtime_hub.hpp"
#include "netherlink/host/device_hub.hpp"
#include "netherlink/link/mux_session.hpp"
#include "netherlink/link/rpc_link.hpp"
#include "netherlink/link/route_auth.hpp"
#include "netherlink/link/rpc_peer.hpp"
#include "netherlink/link/tcp_transport.hpp"
#include "netherlink/link/transport_registry.hpp"
#include "test_support.hpp"

#include <asio.hpp>

#include <chrono>
#include <functional>
#include <future>
#include <map>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;
using nl::ErrorCode;

// 在独立线程上运行一个 io_context；测试线程通过 call() 投递并同步等待。
class IoThread {
public:
    IoThread() : work_(asio::make_work_guard(io_)), thread_([this] { io_.run(); }) {}

    ~IoThread() { stop(); }

    // 先停线程，再销毁依附于它的对象（hub、registry 等），避免与 io 线程竞争。
    void stop() {
        if (thread_.joinable()) {
            work_.reset();
            io_.stop();
            thread_.join();
        }
    }

    template <class F>
    auto call(F function) {
        using R = decltype(function());
        std::promise<R> promise;
        auto            future = promise.get_future();
        asio::post(io_, [&] {
            if constexpr (std::is_void_v<R>) {
                function();
                promise.set_value();
            } else {
                promise.set_value(function());
            }
        });
        return future.get();
    }

    asio::io_context& io() { return io_; }

private:
    asio::io_context                                             io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::thread                                                 thread_;
};

bool waitUntil(const std::function<bool()>& condition, const std::chrono::milliseconds limit = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return condition();
}

nl::link::Endpoint loopback(const std::uint16_t port) {
    nl::link::Endpoint endpoint;
    endpoint.host = "127.0.0.1";
    endpoint.port = port;
    return endpoint;
}

// ---- RpcPeer：两个 peer 经 post 互相投递，不经网络 ----------------------------

void rpcPeerSemantics() {
    asio::io_context io;
    std::shared_ptr<nl::link::RpcPeer> left;
    std::shared_ptr<nl::link::RpcPeer> right;

    auto methods = std::make_shared<nl::link::RpcMethodTable>();
    (*methods)["echo"]  = [](const json& params, const nl::link::RpcReply& reply) { reply(params); };
    (*methods)["fail"]  = [](const json&, const nl::link::RpcReply& reply) {
        reply(nl::makeError(ErrorCode::game_not_running, "no game", "launch it"));
    };
    (*methods)["boom"]  = [](const json&, const nl::link::RpcReply&) { throw std::runtime_error("kaboom"); };
    (*methods)["never"] = [](const json&, const nl::link::RpcReply&) {};
    (*methods)["twice"] = [](const json&, const nl::link::RpcReply& reply) {
        reply(json(1));
        reply(json(2)); // 第二次无效
    };
    auto later = std::make_shared<asio::steady_timer>(io);
    (*methods)["later"] = [later](const json&, const nl::link::RpcReply& reply) {
        later->expires_after(20ms);
        later->async_wait([reply](const asio::error_code&) { reply(json("late")); });
    };

    left = nl::link::RpcPeer::create(io, [&](std::string_view text) -> nl::Result<void> {
        asio::post(io, [&, copy = std::string(text)] { CHECK(right->receive(copy).ok()); });
        return {};
    }, nullptr);
    right = nl::link::RpcPeer::create(io, [&](std::string_view text) -> nl::Result<void> {
        asio::post(io, [&, copy = std::string(text)] { CHECK(left->receive(copy).ok()); });
        return {};
    }, methods);

    // 回调按完成先后到达，不按发起顺序：按方法名收集
    std::map<std::string, nl::Result<json>> results;
    for (const auto* name : {"echo", "missing", "fail", "boom", "never", "twice", "later"}) {
        const auto timeout = std::string(name) == "never" ? 50ms : 1000ms;
        left->call(name, std::string(name) == "echo" ? json{{"x", 1}} : json::object(), timeout,
                   [&results, key = std::string(name)](nl::Result<json> result) { results.emplace(key, std::move(result)); });
    }
    io.run_for(300ms);
    io.restart();

    CHECK(results.size() == 7);
    auto failedWith = [&](const char* name, const ErrorCode code) {
        const auto found = results.find(name);
        return found != results.end() && !found->second.ok() && found->second.error().code == code;
    };
    auto succeeded = [&](const char* name, const json& value) {
        const auto found = results.find(name);
        return found != results.end() && found->second.ok() && found->second.value() == value;
    };
    CHECK(succeeded("echo", json({{"x", 1}})));
    CHECK(failedWith("missing", ErrorCode::not_implemented));
    CHECK(failedWith("fail", ErrorCode::game_not_running));
    CHECK(failedWith("fail", ErrorCode::game_not_running) && results.at("fail").error().hint == "launch it");
    CHECK(failedWith("boom", ErrorCode::internal_error));
    CHECK(failedWith("never", ErrorCode::timeout));
    CHECK(succeeded("twice", json(1)));
    CHECK(succeeded("later", json("late")));

    // shutdown：未完成的请求以关闭原因失败，之后的调用立即失败
    std::optional<nl::Result<json>> pending;
    left->call("never", json::object(), 10s, [&](nl::Result<json> result) { pending = std::move(result); });
    io.run_for(50ms);
    io.restart();
    CHECK(left->pending() == 1);
    left->shutdown(nl::makeError(ErrorCode::device_offline, "gone"));
    CHECK(pending && !pending->ok() && pending->error().code == ErrorCode::device_offline);
    std::optional<nl::Result<json>> after;
    left->call("echo", json::object(), 1s, [&](nl::Result<json> result) { after = std::move(result); });
    CHECK(after && !after->ok());

    // 非法消息由调用方关闭链路
    CHECK(!right->receive("not json").ok());
}

// ---- 心跳：对端只连不说话，idleTimeout 后关闭 ------------------------------

void muxIdleTimeout() {
    IoThread pc;
    auto     registry = nl::link::makeDefaultTransportRegistry(pc.io());
    std::promise<std::unique_ptr<nl::link::IByteStream>> acceptedPromise;
    auto     acceptedFuture = acceptedPromise.get_future();
    auto     listened       = pc.call([&] {
        return registry.find(loopback(0)).value()->listen(loopback(0), [&](auto stream) {
            acceptedPromise.set_value(std::move(stream).value());
        });
    });
    CHECK(listened.ok());

    asio::io_context      client;
    asio::ip::tcp::socket silent(client);
    silent.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), listened.value().port));
    auto stream = acceptedFuture.get();

    std::promise<nl::Error> closed;
    auto                    closedFuture = closed.get_future();
    nl::link::MuxSessionOptions options;
    options.heartbeatInterval = 50ms;
    options.idleTimeout       = 200ms;
    auto session = pc.call([&] {
        auto created = nl::link::MuxSession::create(pc.io(), std::move(stream), options);
        created->start({{}, [&](const nl::Error& reason) { closed.set_value(reason); }});
        return created;
    });
    CHECK(closedFuture.wait_for(3s) == std::future_status::ready);
    if (closedFuture.valid()) {
        CHECK(closedFuture.get().code == ErrorCode::timeout);
    }
    CHECK(pc.call([&] { return session->closed(); }));
    pc.call([&] { registry.find(loopback(0)).value()->stopListening(); });
    pc.stop();
}

// ---- DeviceHub ↔ PcLink ----------------------------------------------------

struct PcSide {
    explicit PcSide(std::string token, std::uint16_t port = 0, std::string routeKey = {}) : registry(nl::link::makeDefaultTransportRegistry(io.io())) {
        nl::host::DeviceHubOptions options;
        if (!routeKey.empty()) {
            options.pairedKeys["phone"] = routeKey;
            options.routeHosts = [] { return std::vector<std::string>{
                "100.64.0.42", "192.168.1.42", "192.168.1.42", "8.8.8.8", "127.0.0.1", "malformed"
            }; };
        }
        options.listen       = loopback(port);
        options.token        = std::move(token);
        options.pcId         = "pc-test";
        options.pcName       = "Test PC";
        options.helloTimeout = 500ms;
        hub      = nl::host::DeviceHub::create(io.io(), registry, options);
        auto started = io.call([&] { return hub->start(); });
        if (!started) throw std::runtime_error(started.error().message);
        endpoint = std::move(started).value();
    }

    ~PcSide() {
        io.call([&] { hub->stop(); });
        io.stop();
    }

    nl::Result<json> request(const std::string& method, json params, std::string device = {}, std::chrono::milliseconds timeout = 2s) {
        auto promise = std::make_shared<std::promise<nl::Result<json>>>();
        auto future  = promise->get_future();
        io.call([&] {
            hub->request(device, method, std::move(params), timeout, [promise](nl::Result<json> result) {
                promise->set_value(std::move(result));
            });
        });
        return future.get();
    }

    json status() { return io.call([&] { return hub->status(); }); }
    std::size_t deviceCount() { return status()["devices"].size(); }

    IoThread                             io;
    nl::link::TransportRegistry          registry;
    std::shared_ptr<nl::host::DeviceHub> hub;
    nl::link::Endpoint                   endpoint;
};

struct DeviceSide {
    DeviceSide(const nl::link::Endpoint& endpoint, std::string token, std::string id = "device-1",
               std::shared_ptr<nl::link::RpcMethodTable> methods = nullptr)
        : DeviceSide(std::vector<nl::link::Endpoint>{endpoint}, std::move(token), std::move(id), std::move(methods)) {}

    DeviceSide(std::vector<nl::link::Endpoint> endpoints, std::string token, std::string id = "device-1",
               std::shared_ptr<nl::link::RpcMethodTable> methods = nullptr, std::chrono::milliseconds pairingTimeout = 0ms,
               bool verify = false, bool automatic = true)
        : registry(nl::link::makeDefaultTransportRegistry(io.io())) {
        if (!methods) {
            methods = std::make_shared<nl::link::RpcMethodTable>();
            (*methods)["echo"] = [id](const json& params, const nl::link::RpcReply& reply) {
                reply(json{{"from", id}, {"params", params}});
            };
        }
        nl::agent::PcLinkOptions options;
        options.endpoints    = std::move(endpoints);
        options.token        = std::move(token);
        options.deviceId     = id;
        options.deviceName   = "Phone " + id;
        options.agentVersion = "test";
        options.minBackoff   = 50ms;
        options.maxBackoff   = 200ms;
        options.helloTimeout = 1s;
        options.pairingTimeout = pairingTimeout;
        options.verifyRoutes = verify;
        options.automatic = automatic;
        if (verify) options.probeInterval = 50ms;
        link = nl::agent::PcLink::create(io.io(), registry, options, methods);
        io.call([&] { link->start(); });
    }

    ~DeviceSide() {
        io.call([&] { link->stop(); });
        io.stop();
    }

    json        status() { return io.call([&] { return link->status(); }); }
    std::string state() { return status().value("state", ""); }

    IoThread                           io;
    nl::link::TransportRegistry        registry;
    std::shared_ptr<nl::agent::PcLink> link;
};

void handshakeAndRequest() {
    PcSide pc("secret-token");
    CHECK(!pc.request("echo", json::object()).ok()); // 还没有设备
    CHECK(pc.request("echo", json::object()).error().code == ErrorCode::device_offline);

    DeviceSide device(pc.endpoint, "secret-token");
    CHECK(waitUntil([&] { return device.state() == "online"; }));
    CHECK(waitUntil([&] { return pc.deviceCount() == 1; }));
    CHECK(device.status()["pc"].value("id", "") == "pc-test");

    auto echoed = pc.request("echo", {{"n", 7}});
    CHECK(echoed.ok());
    if (echoed.ok()) {
        CHECK(echoed.value()["from"] == "device-1");
        CHECK(echoed.value()["params"]["n"] == 7);
    }
    CHECK(pc.request("echo", json::object(), "device-1").ok());
    CHECK(pc.request("echo", json::object(), "Phone device-1").ok()); // 按名称
    CHECK(pc.request("echo", json::object(), "nope").error().code == ErrorCode::device_offline);
    CHECK(pc.request("missing", json::object()).error().code == ErrorCode::not_implemented);

    const auto devices = pc.status()["devices"];
    CHECK(devices.size() == 1 && devices[0]["agent_version"] == "test");
}

// 回复超过单个 mux 帧的上限（1 MiB）：对方立即收到 frame_too_large，而不是等到超时；链路照常可用
void oversizedReplyFailsFast() {
    PcSide pc("secret-token");
    auto   methods = std::make_shared<nl::link::RpcMethodTable>();
    (*methods)["echo"] = [](const json& params, const nl::link::RpcReply& reply) { reply(params); };
    (*methods)["huge"] = [](const json&, const nl::link::RpcReply& reply) {
        reply(json{{"data", std::string(1536 * 1024, 'x')}});
    };
    DeviceSide device(pc.endpoint, "secret-token", "device-1", methods);
    CHECK(waitUntil([&] { return device.state() == "online"; }));
    CHECK(waitUntil([&] { return pc.deviceCount() == 1; }));

    const auto started = std::chrono::steady_clock::now();
    auto       huge    = pc.request("huge", json::object(), {}, 10s);
    CHECK(!huge.ok() && huge.error().code == ErrorCode::frame_too_large);
    CHECK(std::chrono::steady_clock::now() - started < 5s);
    CHECK(!huge.ok() && huge.error().message.find("'huge'") != std::string::npos);

    auto echoed = pc.request("echo", {{"n", 1}});
    CHECK(echoed.ok() && echoed.value() == json({{"n", 1}}));
    CHECK(device.state() == "online");
}

// 多个端点（USB 回环在前、局域网在后）：第一个连不上就换下一个；回环端点上的拒绝只跳过它
void triesEndpointsInOrder() {
    PcSide pc("secret-token");
    auto   closed = pc.endpoint;
    closed.port   = 1; // 没人监听：连接被拒绝
    DeviceSide device(std::vector<nl::link::Endpoint>{closed, pc.endpoint}, "secret-token");
    CHECK(waitUntil([&] { return device.state() == "online"; }));
    CHECK(device.status().value("endpoint", "") == nl::link::toUri(pc.endpoint));
    CHECK(device.status().value("route", "") == "usb"); // 127.0.0.1 是回环端点
    CHECK(device.status()["endpoints"].size() == 2);
    CHECK(waitUntil([&] { return pc.deviceCount() == 1; }));
    CHECK(pc.status()["devices"][0].value("route", "") == "usb");

    PcSide other("other-token"); // 例如另一台电脑的 adb reverse：拒绝这台设备
    DeviceSide skipped(std::vector<nl::link::Endpoint>{other.endpoint, pc.endpoint}, "secret-token", "device-2");
    CHECK(waitUntil([&] { return skipped.state() == "online"; }));
    CHECK(skipped.status().value("endpoint", "") == nl::link::toUri(pc.endpoint));
}

void pairingDeadlineAndRecovery() {
    // TCP 接受了连接，但不回应 hello。总期限必须能打断握手，网络变化不能重启已过期的配对。
    asio::io_context io;
    asio::ip::tcp::acceptor silent(io, {asio::ip::address_v4::loopback(), 0});
    DeviceSide stuck({loopback(silent.local_endpoint().port())}, "482193", "silent", nullptr, 350ms);
    CHECK(waitUntil([&] { return stuck.state() == "handshaking"; }));
    CHECK(waitUntil([&] { return stuck.state() == "timed_out"; }));
    stuck.io.call([&] { stuck.link->retryIfWaiting(); });
    CHECK(stuck.state() == "timed_out");
    CHECK(stuck.status()["attempts"] == 1);

    PcSide pc("secret-token");
    auto unavailable = pc.endpoint;
    unavailable.port = 1;
    auto alternate = pc.endpoint;
    alternate.host = "127.0.0.2";
    DeviceSide device({unavailable, pc.endpoint, alternate}, "secret-token", "fallback", nullptr, 4s);
    CHECK(waitUntil([&] { return device.state() == "online"; }));
    CHECK(device.status()["endpoint"] == nl::link::toUri(pc.endpoint));
    CHECK(device.status()["endpoints"] == json::array({nl::link::toUri(pc.endpoint), nl::link::toUri(alternate)}));
}

void pairedRouteSelection() {
    CHECK(nl::link::isRouteAddress("100.64.0.1"));
    CHECK(nl::link::isRouteAddress("100.127.255.254"));
    CHECK(!nl::link::isRouteAddress("100.128.0.1"));
    CHECK(!nl::link::isRouteAddress("198.18.0.1"));
    const auto key = nl::link::routeNonce();
    PcSide pc("", 0, key);
    PcSide other("", 0, nl::link::routeNonce());
    {
        // 同一 IP 段中另一台电脑即使也运行着 nlk，也不能抢走当前连接。
        DeviceSide phone({other.endpoint, pc.endpoint}, key, "phone", nullptr, 0ms, true);
        CHECK(waitUntil([&] { return phone.state() == "online"; }));
        const auto status = phone.status();
        CHECK(status["endpoints"] == json::array({nl::link::toUri(other.endpoint), nl::link::toUri(pc.endpoint)}));
        const auto port = std::to_string(pc.endpoint.port);
        CHECK(status["discovered"] == json::array({"nl+tcp://100.64.0.42:" + port, "nl+tcp://192.168.1.42:" + port}));
        // 发现候选地址不会触发 Java 端重写已保存的名称、排序和停用项。
        CHECK(!phone.io.call([&] { return phone.link->takeIssuedToken(); }));
        CHECK(waitUntil([&] { return other.status().value("accepted_connections", 0) >= 2; }));
        CHECK(other.deviceCount() == 0);
        for (const auto& target : {pc.endpoint, other.endpoint}) {
            std::promise<int> promise;
            auto measured = promise.get_future();
            phone.io.call([&] { phone.link->testRoute(target, [&](int ms) { promise.set_value(ms); }); });
            CHECK((measured.get() >= 0) == (target == pc.endpoint));
        }
        CHECK(phone.status()["connects"] == 1);
        CHECK(pc.request("echo", json::object()).ok());
    }
    {
        DeviceSide phone({pc.endpoint}, key, "phone", nullptr, 0ms, true, false);
        CHECK(waitUntil([&] { return phone.state() == "online"; }));
        CHECK(phone.status()["endpoints"].size() == 1);
    }
    {
        DeviceSide phone({other.endpoint}, key, "phone", nullptr, 0ms, true, false);
        CHECK(waitUntil([&] { return phone.status().value("attempts", 0) > 1; }));
        CHECK(phone.status()["connects"] == 0);
    }
}

void pairedRouteFailures() {
    const auto key = nl::link::routeNonce();
    PcSide forgotten("");
    PcSide valid("", 0, key);
    {
        DeviceSide phone({forgotten.endpoint, valid.endpoint}, key, "phone", nullptr, 0ms, true);
        CHECK(waitUntil([&] { return phone.state() == "online"; }));
        CHECK(phone.status()["attempts"] == 2);
    }
    {
        auto unavailable = loopback(1);
        DeviceSide phone({forgotten.endpoint, unavailable}, key, "phone", nullptr, 0ms, true);
        CHECK(waitUntil([&] { return phone.state() == "rejected"; }));
        CHECK(phone.status()["attempts"] == 2);
        CHECK(phone.status()["last_error"]["code"] == "device_not_paired");
    }
    {
        // 开发控制台 --token 模式也能进行挑战应答。
        PcSide console(key);
        DeviceSide phone({console.endpoint}, key, "phone", nullptr, 0ms, true);
        CHECK(waitUntil([&] { return phone.state() == "online"; }));
    }

    // 旧电脑只注册 hello，收到 challenge 时由真实 RPC 层返回 method_not_found。
    IoThread legacy;
    auto registry = nl::link::makeDefaultTransportRegistry(legacy.io());
    auto methods = std::make_shared<nl::link::RpcMethodTable>();
    int hellos = 0;
    (*methods)["link.hello"] = [&](const json&, const nl::link::RpcReply& reply) {
        ++hellos;
        reply(json{{"pc", json::object()}, {"token", key}});
    };
    std::optional<nl::link::RpcLink> session;
    auto endpoint = legacy.call([&] {
        return registry.find(loopback(0)).value()->listen(loopback(0), [&](auto stream) {
            if (stream) session = nl::link::openRpcLink(legacy.io(), std::move(stream).value(), methods, [](const auto&) {});
        }).value();
    });
    {
        DeviceSide phone({endpoint}, "123456", "phone", nullptr, 2s);
        CHECK(waitUntil([&] { return phone.state() == "online"; }));
        legacy.call([&] { session->close(nl::makeError(ErrorCode::device_offline, "restart")); });
        CHECK(waitUntil([&] { return phone.state() == "upgrade_required"; }));
    }
    {
        DeviceSide phone({endpoint, loopback(1)}, key, "phone", nullptr, 0ms, true);
        CHECK(waitUntil([&] { return phone.state() == "upgrade_required"; }));
        CHECK(phone.status()["last_error"]["code"] == "not_implemented");
    }
    {
        DeviceSide phone({forgotten.endpoint, endpoint}, key, "phone", nullptr, 0ms, true);
        CHECK(waitUntil([&] { return phone.state() == "rejected"; }));
        CHECK(phone.status()["attempts"] == 2);
    }
    legacy.stop();
    CHECK(hellos == 1); // 首次配对后绝不再回退到明文 hello。
}

void promoteOnlyWhenIdle() {
    const auto key = nl::link::routeNonce();
    auto preferred = std::make_unique<PcSide>("", 0, key);
    const auto endpoint = preferred->endpoint;
    preferred.reset();
    PcSide fallback("", 0, key);
    auto methods = std::make_shared<nl::link::RpcMethodTable>();
    std::promise<nl::link::RpcReply> pending;
    (*methods)["hold"] = [&](const json&, const nl::link::RpcReply& reply) { pending.set_value(reply); };
    DeviceSide phone({endpoint, fallback.endpoint}, key, "phone", methods, 0ms, true);
    CHECK(waitUntil([&] { return phone.state() == "online"; }));
    auto task = std::async(std::launch::async, [&] { return fallback.request("hold", json::object(), "", 8s); });
    auto future = pending.get_future();
    if (future.wait_for(3s) != std::future_status::ready) {
        CHECK(false);
        return;
    }
    auto reply = future.get();
    preferred = std::make_unique<PcSide>("", endpoint.port, key);
    CHECK(waitUntil([&] { return preferred->status().value("accepted_connections", 0) >= 2; }));
    CHECK(phone.status()["endpoint"] == nl::link::toUri(fallback.endpoint));
    phone.io.call([&] { reply(json::object()); });
    CHECK(task.get().ok());
    CHECK(waitUntil([&] { return preferred->deviceCount() == 1; }));
}

void wrongTokenIsRejected() {
    PcSide     pc("right");
    DeviceSide device(pc.endpoint, "wrong");
    CHECK(waitUntil([&] { return device.state() == "rejected"; }));
    CHECK(device.status()["last_error"].value("code", "") == "device_not_paired");
    std::this_thread::sleep_for(300ms); // 被拒后不重试
    CHECK(device.status().value("attempts", 0) == 1);
    CHECK(pc.deviceCount() == 0);
    CHECK(waitUntil([&] { return pc.status().value("rejected_connections", 0) == 1; }));
}

void silentClientIsDropped() {
    PcSide                pc("token");
    asio::io_context      client;
    asio::ip::tcp::socket socket(client);
    socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), pc.endpoint.port));
    // helloTimeout 500ms 后 PC 关闭连接
    std::array<char, 16> buffer{};
    asio::error_code      error;
    socket.read_some(asio::buffer(buffer), error);
    CHECK(error); // EOF 或连接被重置
    CHECK(waitUntil([&] { return pc.status().value("rejected_connections", 0) == 1; }));
}

void reconnectsAfterPcRestart() {
    std::uint16_t port = 0;
    auto          first = std::make_unique<PcSide>("token");
    port                = first->endpoint.port;
    DeviceSide device({first->endpoint}, "token", "device-1", nullptr, 500ms);
    CHECK(waitUntil([&] { return device.state() == "online"; }));
    std::this_thread::sleep_for(550ms); // 首次握手成功后配对时限不再影响链路
    CHECK(device.state() == "online");

    first.reset(); // PC 侧停止：设备进入退避
    CHECK(waitUntil([&] { return device.state() == "backoff" || device.state() == "connecting"; }));

    PcSide second("token", port); // 同一端口重新监听
    device.io.call([&] { device.link->retryIfWaiting(); });
    CHECK(waitUntil([&] { return device.state() == "online"; }));
    CHECK(second.request("echo", json::object()).ok());
    CHECK(device.status().value("connects", 0) == 2);
}

void sameDeviceReplacesOldConnection() {
    PcSide     pc("token");
    DeviceSide first(pc.endpoint, "token", "phone");
    CHECK(waitUntil([&] { return first.state() == "online"; }));
    {
        DeviceSide second(pc.endpoint, "token", "phone");
        CHECK(waitUntil([&] { return second.state() == "online"; }));
        CHECK(pc.deviceCount() == 1);
        CHECK(pc.request("echo", json::object()).ok());
    }
    // 两个设备 ID 时必须指定
    DeviceSide other(pc.endpoint, "token", "tablet");
    CHECK(waitUntil([&] { return pc.deviceCount() == 2; }));
    CHECK(pc.request("echo", json::object()).error().code == ErrorCode::invalid_argument);
    auto tablet = pc.request("echo", json::object(), "tablet");
    CHECK(tablet.ok() && tablet.value()["from"] == "tablet");
}

// ---- 配对码 --------------------------------------------------------------

void pairingCodeIssuesLongTermToken() {
    PcSide pc("");
    std::vector<std::string> paired;
    std::vector<std::string> closed;
    pc.io.call([&] {
        pc.hub->setOnPaired([&](const json&, const std::string& token) { paired.push_back(token); });
        pc.hub->setOnPairingClosed([&](const std::string& reason) { closed.push_back(reason); });
        nl::host::PairingOffer offer;
        offer.code = "482193";
        return pc.hub->openPairing(offer).ok();
    });
    CHECK(pc.status()["pairing"].value("open", false));

    std::string issued;
    {
        DeviceSide device(pc.endpoint, "482193", "phone");
        CHECK(waitUntil([&] { return device.state() == "online"; }));
        auto token = device.io.call([&] { return device.link->takeIssuedToken(); });
        CHECK(token.has_value() && token->size() == 32);
        issued = token.value_or("");
        CHECK(!device.io.call([&] { return device.link->takeIssuedToken(); }).has_value()); // 只返回一次
    }
    CHECK(waitUntil([&] { return pc.io.call([&] { return paired.size() == 1 && closed.size() == 1; }); }));
    CHECK(pc.io.call([&] { return paired.front() == issued && closed.front() == "paired"; }));
    CHECK(!pc.status()["pairing"].value("open", true));

    // 之后用长期凭据重连；配对码随窗口关闭而失效
    DeviceSide again(pc.endpoint, issued, "phone");
    CHECK(waitUntil([&] { return again.state() == "online"; }));
    DeviceSide stale(pc.endpoint, "482193", "tablet");
    CHECK(waitUntil([&] { return stale.state() == "rejected"; }));
}

void wrongPairingCodesCloseTheWindow() {
    PcSide pc("");
    std::string closedReason;
    pc.io.call([&] {
        pc.hub->setOnPairingClosed([&](const std::string& reason) { closedReason = reason; });
        nl::host::PairingOffer offer;
        offer.code        = "111111";
        offer.maxAttempts = 2;
        return pc.hub->openPairing(offer).ok();
    });
    {
        DeviceSide first(pc.endpoint, "000000", "a");
        CHECK(waitUntil([&] { return first.state() == "rejected"; }));
        CHECK(first.status()["last_error"].value("code", "") == "device_not_paired");
    }
    {
        DeviceSide second(pc.endpoint, "000001", "b");
        CHECK(waitUntil([&] { return second.state() == "rejected"; }));
    }
    CHECK(waitUntil([&] { return pc.io.call([&] { return closedReason == "too_many_attempts"; }); }));
    DeviceSide right(pc.endpoint, "111111", "c"); // 窗口已关闭：正确的码也不再接受
    CHECK(waitUntil([&] { return right.state() == "rejected"; }));
}

// 手机上残留的旧长期凭据（不是 6 位数字）被拒绝，但不消耗配对窗口的尝试次数
void staleTokensDoNotUsePairingAttempts() {
    PcSide pc("");
    pc.io.call([&] {
        nl::host::PairingOffer offer;
        offer.code        = "111111";
        offer.maxAttempts = 1;
        return pc.hub->openPairing(offer).ok();
    });
    for (int round = 0; round < 3; ++round) {
        DeviceSide stale(pc.endpoint, "87c50b61bc2b62789f4571fecc1dbe95", "old" + std::to_string(round));
        CHECK(waitUntil([&] { return stale.state() == "rejected"; }));
    }
    CHECK(pc.status()["pairing"].value("open", false));
    CHECK(pc.status()["pairing"].value("failures", -1) == 0);
    DeviceSide right(pc.endpoint, "111111", "phone");
    CHECK(waitUntil([&] { return right.state() == "online"; }));
}

void pairingWindowExpires() {
    PcSide pc("");
    pc.io.call([&] {
        nl::host::PairingOffer offer;
        offer.oneTimeToken = "0123456789abcdef";
        offer.duration     = std::chrono::seconds(1);
        return pc.hub->openPairing(offer).ok();
    });
    std::this_thread::sleep_for(1300ms);
    CHECK(!pc.status()["pairing"].value("open", true));
    DeviceSide late(pc.endpoint, "0123456789abcdef", "phone");
    CHECK(waitUntil([&] { return late.state() == "rejected"; }));
}

// ---- 完整链：PC → agent → RuntimeHub → 游戏内运行时 -------------------------

void execReachesTheRuntime() {
    PcSide pc("token");

    IoThread agentIo;
    auto     runtimeHub = nl::agent::RuntimeHub::create(agentIo.io(), {"127.0.0.1", 0, 1s});
    const auto runtimePort = agentIo.call([&] { return runtimeHub->start().value(); });
    auto methods = std::make_shared<nl::link::RpcMethodTable>();
    nl::agent::addGameMethods(*methods, runtimeHub, [&] { return json{{"runtime", runtimeHub->status()}}; });

    auto registry = nl::link::makeDefaultTransportRegistry(agentIo.io());
    nl::agent::PcLinkOptions options;
    options.endpoints = {pc.endpoint};
    options.token    = "token";
    options.deviceId = "phone";
    auto link        = nl::agent::PcLink::create(agentIo.io(), registry, options, methods);
    agentIo.call([&] { link->start(); });
    CHECK(waitUntil([&] { return pc.deviceCount() == 1; }));

    // 游戏未运行
    auto notRunning = pc.request("game.exec", {{"side", "client"}, {"code", "1+1"}});
    CHECK(pc.request("game.automation", {{"op", "observe"}}).error().code == ErrorCode::game_not_running);
    CHECK(pc.request("game.automation", {{"op", "act"}, {"timeout_ms", 60001}}).error().code == ErrorCode::invalid_argument);
    CHECK(!notRunning.ok() && notRunning.error().code == ErrorCode::game_not_running);
    CHECK(pc.request("game.exec", {{"side", "nowhere"}, {"code", "1"}}).error().code == ErrorCode::invalid_argument);
    CHECK(pc.request("game.exec", {{"side", "client"}}).error().code == ErrorCode::invalid_argument);
    CHECK(pc.request("game.exec", {{"side", "client"}, {"code", "1"}, {"timeout_ms", -1}}).error().code
          == ErrorCode::invalid_argument);

    const auto token = agentIo.call([&] { return runtimeHub->openSession(); });
    nl::test::FakeRuntime runtime(runtimePort);
    runtime.hello(token);
    CHECK(waitUntil([&] { return agentIo.call([&] { return runtimeHub->status().value("connected", false); }); }));

    std::thread observer([&] {
        auto message = runtime.receive();
        if (message) {
            runtime.send({{"jsonrpc", "2.0"}, {"id", (*message)["id"]},
                          {"result", {{"method", (*message)["method"]}, {"params", (*message)["params"]}}}});
        }
    });
    auto observation = pc.request("game.automation", {{"op", "find"}, {"text", "主线关卡"}});
    observer.join();
    CHECK(observation && observation.value()["method"] == "game.automation");
    CHECK(observation && observation.value()["params"]["text"] == "主线关卡");
    CHECK(observation && observation.value()["params"]["timeout_ms"] == 10000);

    // 运行时在独立线程中应答：py.exec 回显代码，运行时内的 Python 异常作为正常结果返回
    std::thread responder([&] {
        for (int index = 0; index < 2; ++index) {
            auto message = runtime.receive();
            if (!message) {
                return;
            }
            const auto code = (*message)["params"].value("code", "");
            json       result{{"side", (*message)["params"]["side"]}, {"value", code}, {"exception", nullptr}};
            if (code == "1/0") {
                result["exception"] = {{"type", "ZeroDivisionError"}, {"message", "integer division or modulo by zero"}};
            }
            runtime.send({{"jsonrpc", "2.0"}, {"id", (*message)["id"]}, {"result", result}});
        }
    });
    auto ok = pc.request("game.exec", {{"side", "server"}, {"code", "40+2"}});
    CHECK(ok.ok());
    if (ok.ok()) {
        CHECK(ok.value()["side"] == "server");
        CHECK(ok.value()["value"] == "40+2");
    }
    auto raised = pc.request("game.exec", {{"side", "client"}, {"code", "1/0"}});
    CHECK(raised.ok() && raised.value()["exception"]["type"] == "ZeroDivisionError");
    responder.join();

    // 运行时不应答：agent 先报运行时超时（timeout_ms），PC 的链路超时留有余量
    auto slow = pc.request("game.exec", {{"side", "client"}, {"code", "sleep"}, {"timeout_ms", 200}}, {}, 3s);
    CHECK(!slow.ok() && slow.error().code == ErrorCode::timeout);

    auto status = pc.request("agent.status", json::object());
    CHECK(status.ok() && status.value()["runtime"].value("connected", false));

    runtime.close();
    agentIo.call([&] {
        link->stop();
        runtimeHub->stop();
    });
    agentIo.stop();
}

} // namespace

int main() {
    triesEndpointsInOrder();
    pairingDeadlineAndRecovery();
    rpcPeerSemantics();
    muxIdleTimeout();
    handshakeAndRequest();
    oversizedReplyFailsFast();
    pairedRouteSelection();
    pairedRouteFailures();
    promoteOnlyWhenIdle();
    wrongTokenIsRejected();
    silentClientIsDropped();
    reconnectsAfterPcRestart();
    sameDeviceReplacesOldConnection();
    pairingCodeIssuesLongTermToken();
    wrongPairingCodesCloseTheWindow();
    staleTokensDoNotUsePairingAttempts();
    pairingWindowExpires();
    execReachesTheRuntime();
    return nl::test::finish("link_session_tests");
}
