// nl_link_console：开发 NetherLink 本身用的 PC 侧链路控制台（不属于产品，nlk daemon 落地后由它取代）。
//
// 在 PC 上监听，等设备拨入并完成握手，然后依次执行动作，每个动作在 stdout 输出一行 JSON：
//
//   nl_link_console --listen nl+tcp://127.0.0.1:47100 --token <hex> [--wait 120] [--timeout 30] <action>...
//
// 动作：
//   status                    agent.status
//   ping                      game.ping
//   exec:client:<code>        game.exec（代码原样，单行）
//   exec:server:<code>
//   file:client:<path>        game.exec，代码取自文件（UTF-8）
//   file:server:<path>
//   devices                   PC 侧看到的设备列表
//   sleep:<ms>
// 不给动作时进入交互模式：从 stdin 逐行读 {"method":"...","params":{...}}，逐行输出结果，EOF 退出。
//
// 模拟器访问宿主机回环用 10.0.2.2，所以监听 127.0.0.1 即可；真机需监听 0.0.0.0 并放行防火墙。

#include "netherlink/host/device_hub.hpp"
#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/transport_registry.hpp"

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;

std::string randomHex(const std::size_t bytes) {
    std::random_device device;
    std::ostringstream text;
    for (std::size_t index = 0; index < bytes; ++index) {
        char buffer[3];
        std::snprintf(buffer, sizeof buffer, "%02x", device() & 0xFFU);
        text << buffer;
    }
    return text.str();
}

json errorJson(const nl::Error& error) {
    json object{{"code", std::string(nl::toString(error.code))}, {"message", error.message}};
    if (!error.hint.empty()) {
        object["hint"] = error.hint;
    }
    return object;
}

void emit(const json& line) {
    std::cout << line.dump(-1, ' ', false, json::error_handler_t::replace) << std::endl;
}

struct Options {
    std::string              listen = "nl+tcp://127.0.0.1:47100";
    std::string              token;
    std::string              device;
    int                      waitSeconds    = 120;
    int                      timeoutSeconds = 30;
    std::vector<std::string> actions;
};

int usage() {
    std::cerr << "usage: nl_link_console [--listen <nl+tcp://ip:port>] [--token <hex>] [-d <device>] [--wait <s>] "
                 "[--timeout <s>] [action...]\n"
                 "actions: status | ping | devices | exec:<side>:<code> | file:<side>:<path> | sleep:<ms>\n";
    return 2;
}

class Console {
public:
    explicit Console(Options options) : options_(std::move(options)), work_(asio::make_work_guard(io_)) {}

    ~Console() {
        asio::post(io_, [this] {
            if (hub_) {
                hub_->stop();
            }
        });
        work_.reset();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    int run() {
        auto endpoint = nl::link::parseEndpoint(options_.listen);
        if (!endpoint) {
            std::cerr << endpoint.error().message << '\n';
            return 2;
        }
        registry_ = std::make_unique<nl::link::TransportRegistry>(nl::link::makeDefaultTransportRegistry(io_));
        nl::host::DeviceHubOptions hubOptions;
        hubOptions.listen = endpoint.value();
        hubOptions.token  = options_.token;
        hubOptions.pcId   = "dev-console";
        hubOptions.pcName = "nl_link_console";
        hub_              = nl::host::DeviceHub::create(io_, *registry_, std::move(hubOptions));
        auto online       = std::make_shared<std::promise<json>>();
        auto onlineFuture = online->get_future();
        hub_->setOnDeviceOnline([online, fired = false](const json& device) mutable {
            emit({{"event", "device_online"}, {"device", device}});
            if (!fired) {
                fired = true;
                online->set_value(device);
            }
        });
        auto started = hub_->start();
        if (!started) {
            emit({{"event", "listen_failed"}, {"error", errorJson(started.error())}});
            return 3;
        }
        thread_ = std::thread([this] { io_.run(); });
        std::cerr << "listening on " << nl::link::toUri(started.value()) << " token " << options_.token << '\n';
        emit({{"event", "listening"}, {"endpoint", nl::link::toUri(started.value())}});

        if (onlineFuture.wait_for(std::chrono::seconds(options_.waitSeconds)) != std::future_status::ready) {
            emit({{"event", "no_device"}, {"waited_s", options_.waitSeconds}});
            return 3;
        }

        if (options_.actions.empty()) {
            return interactive();
        }
        int exitCode = 0;
        for (const auto& action : options_.actions) {
            exitCode = std::max(exitCode, perform(action));
        }
        return exitCode;
    }

private:
    json call(const std::string& method, json params, const std::chrono::milliseconds timeout) {
        auto promise = std::make_shared<std::promise<json>>();
        auto future  = promise->get_future();
        asio::post(io_, [this, method, params = std::move(params), timeout, promise]() mutable {
            hub_->request(options_.device, method, std::move(params), timeout, [promise](nl::Result<json> result) {
                promise->set_value(result ? json{{"ok", true}, {"result", result.value()}}
                                          : json{{"ok", false}, {"error", errorJson(result.error())}});
            });
        });
        return future.get();
    }

    json snapshot() {
        auto promise = std::make_shared<std::promise<json>>();
        auto future  = promise->get_future();
        asio::post(io_, [this, promise] { promise->set_value(hub_->status()); });
        return future.get();
    }

    int perform(const std::string& action) {
        const auto started = Clock::now();
        const auto execTimeout = std::chrono::milliseconds(options_.timeoutSeconds * 1000LL);
        const auto linkTimeout = execTimeout + std::chrono::seconds(5); // 让 agent 先报运行时超时
        json       outcome;
        if (action == "status") {
            outcome = call("agent.status", json::object(), linkTimeout);
        } else if (action == "ping") {
            outcome = call("game.ping", json::object(), linkTimeout);
        } else if (action == "devices") {
            outcome = {{"ok", true}, {"result", snapshot()}};
        } else if (action.rfind("sleep:", 0) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::stoll(action.substr(6))));
            outcome = {{"ok", true}};
        } else if (action.rfind("exec:", 0) == 0 || action.rfind("file:", 0) == 0) {
            const auto colon = action.find(':', 5);
            if (colon == std::string::npos) {
                return usage();
            }
            const auto side = action.substr(5, colon - 5);
            auto       code = action.substr(colon + 1);
            if (action[0] == 'f') {
                std::ifstream file(code, std::ios::binary);
                if (!file) {
                    emit({{"action", action}, {"ok", false}, {"error", {{"code", "invalid_argument"}, {"message", "cannot read " + code}}}});
                    return 2;
                }
                code.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            }
            outcome = call("game.exec", json{{"side", side}, {"code", code}, {"timeout_ms", execTimeout.count()}}, linkTimeout);
        } else {
            return usage();
        }
        outcome["action"]     = action;
        outcome["elapsed_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        emit(outcome);
        if (!outcome.value("ok", false)) {
            return 1;
        }
        const auto& result = outcome.contains("result") ? outcome["result"] : json();
        return result.is_object() && result.contains("exception") && !result["exception"].is_null() ? 6 : 0;
    }

    int interactive() {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line.empty()) {
                continue;
            }
            const auto request = json::parse(line, nullptr, false);
            if (request.is_discarded() || !request.is_object() || !request.contains("method") || !request["method"].is_string()) {
                emit({{"ok", false}, {"error", {{"code", "invalid_argument"}, {"message", "expected {\"method\":...,\"params\":{...}}"}}}});
                continue;
            }
            auto params  = request.value("params", json::object());
            auto timeout = std::chrono::milliseconds(params.value("timeout_ms", options_.timeoutSeconds * 1000LL))
                         + std::chrono::seconds(5);
            auto outcome = call(request["method"].get<std::string>(), std::move(params), timeout);
            if (request.contains("id")) {
                outcome["id"] = request["id"];
            }
            emit(outcome);
        }
        return 0;
    }

    Options                                                      options_;
    asio::io_context                                             io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::unique_ptr<nl::link::TransportRegistry>                 registry_;
    std::shared_ptr<nl::host::DeviceHub>                         hub_;
    std::thread                                                  thread_;
};

} // namespace

int main(int argc, char** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string arg = argv[index];
        auto next = [&]() -> std::string { return index + 1 < argc ? argv[++index] : std::string{}; };
        if (arg == "--listen") {
            options.listen = next();
        } else if (arg == "--token") {
            options.token = next();
        } else if (arg == "-d" || arg == "--device") {
            options.device = next();
        } else if (arg == "--wait") {
            options.waitSeconds = std::atoi(next().c_str());
        } else if (arg == "--timeout") {
            options.timeoutSeconds = std::atoi(next().c_str());
        } else if (arg == "-h" || arg == "--help") {
            return usage();
        } else {
            options.actions.push_back(arg);
        }
    }
    if (options.token.empty()) {
        options.token = randomHex(16);
    }
    Console console(std::move(options));
    return console.run();
}
