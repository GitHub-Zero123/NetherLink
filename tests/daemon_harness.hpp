#pragma once

// 测试用的 daemon 环境：io 线程、在临时目录里运行的真实 daemon（已信任令牌 phone-token 的手机）。
// daemon_tests 与 mod_sync_tests 共用。

#include "netherlink/host/control.hpp"
#include "netherlink/host/daemon.hpp"
#include "netherlink/link/endpoint.hpp"

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <thread>

namespace nl::test {

using json = nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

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

// 端口 0 由系统分配（解析器只接受 1..65535，所以直接构造）
inline nl::link::Endpoint loopbackAnyPort() {
    nl::link::Endpoint endpoint;
    endpoint.host = "127.0.0.1";
    endpoint.port = 0;
    return endpoint;
}

struct DaemonFixture {
    explicit DaemonFixture(std::string version = "test") {
        home = fs::temp_directory_path() / ("nlk-daemon-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(home);
        std::ofstream(home / "trusted.json") << json::array({{{"token", "phone-token"}, {"device_id", "phone0000000000001"}, {"name", "Test Phone"}}}).dump();
        nl::host::DaemonOptions options;
        options.home    = home;
        options.listen  = loopbackAnyPort();
        options.version = std::move(version);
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

} // namespace nl::test
