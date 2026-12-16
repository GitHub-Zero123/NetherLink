// nl_link_console：开发 NetherLink 本身用的 PC 侧链路控制台（不属于产品，nlk daemon 落地后由它取代）。
//
// 在 PC 上监听，等设备拨入并完成握手，然后依次执行动作，每个动作在 stdout 输出一行 JSON：
//
//   nl_link_console --listen nl+tcp://127.0.0.1:47100 --token <hex> [--wait 120] [--timeout 30] <action>...
//   nl_link_console --pair [--listen nl+tcp://0.0.0.0:47100] [--store <file>] <action>...
//
// --pair：打开 5 分钟的配对窗口，弹出配对窗口（6 位配对码 + 二维码），手机扫码或输入配对码即可配对。
//   配对成功后 PC 发放长期凭据，保存在 --store（默认 %LOCALAPPDATA%\NetherLink\console-trusted.json），
//   之后不带 --pair 启动时，已配对的手机直接用它重连。--pair 时默认监听 0.0.0.0:47100（局域网与模拟器都可达）。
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

#include "netherlink/ui/pairing_window.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#endif

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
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

/** 本机可用的局域网 IPv4 地址（排除回环与链路本地地址）。 */
// 本机可供手机连接的 IPv4 地址，最可能连得上的排在前面（配对窗口显示第一个）：
// 有默认网关的物理网卡（以太网 / Wi-Fi）上的私有地址优先；Hyper-V / WSL 之类没有网关的虚拟网卡靠后；
// 198.18.0.0/15（代理软件 TUN 模式常用的保留段）手机永远连不上，直接去掉。
std::vector<std::string> lanAddresses() {
    std::vector<std::string> result;
#ifdef _WIN32
    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buffer(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size) == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    }
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size) != NO_ERROR) {
        return result;
    }
    std::vector<std::pair<int, std::string>> ranked;
    for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        const bool physical = adapter->IfType == IF_TYPE_ETHERNET_CSMACD || adapter->IfType == IF_TYPE_IEEE80211;
        const bool gateway  = adapter->FirstGatewayAddress != nullptr;
        for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
            const auto* address = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
            const auto  value   = ntohl(address->sin_addr.s_addr);
            const auto  a = value >> 24;
            const auto  b = (value >> 16) & 0xFF;
            if (a == 127 || (a == 169 && b == 254) || (a == 198 && (b == 18 || b == 19))) {
                continue;
            }
            const bool privateRange = a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
            char text[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &address->sin_addr, text, sizeof text);
            ranked.emplace_back((gateway ? 4 : 0) + (physical ? 2 : 0) + (privateRange ? 1 : 0), text);
        }
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& l, const auto& r) { return l.first > r.first; });
    for (auto& entry : ranked) {
        result.push_back(std::move(entry.second));
    }
#endif
    return result;
}

std::string randomCode() {
    std::random_device                  device;
    std::uniform_int_distribution<int>  digit(0, 9);
    std::string                         code;
    for (int index = 0; index < 6; ++index) {
        code.push_back(static_cast<char>('0' + digit(device)));
    }
    return code;
}

std::filesystem::path defaultStore() {
    const char* base = std::getenv("LOCALAPPDATA");
    return std::filesystem::path(base != nullptr ? base : ".") / "NetherLink" / "console-trusted.json";
}

json loadStore(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return json::array();
    }
    auto value = json::parse(file, nullptr, false);
    return value.is_array() ? value : json::array();
}

void saveStore(const std::filesystem::path& path, const json& entries) {
    std::error_code ignored;
    std::filesystem::create_directories(path.parent_path(), ignored);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << entries.dump(2);
}

struct Options {
    std::string              listen = "nl+tcp://127.0.0.1:47100";
    bool                     listenGiven = false;
    bool                     pair = false;
    std::string              store;
    std::string              token;
    std::string              device;
    int                      waitSeconds    = 120;
    int                      timeoutSeconds = 30;
    std::vector<std::string> actions;
};

int usage() {
    std::cerr << "usage: nl_link_console [--pair] [--listen <nl+tcp://ip:port>] [--token <hex>] [--store <file>] "
                 "[-d <device>] [--wait <s>] [--timeout <s>] [action...]\n"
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
        storePath_ = options_.store.empty() ? defaultStore() : std::filesystem::path(options_.store);
        trusted_   = loadStore(storePath_);
        nl::host::DeviceHubOptions hubOptions;
        hubOptions.listen = endpoint.value();
        hubOptions.token  = options_.token;
        for (const auto& entry : trusted_) {
            if (entry.is_object() && entry.contains("token") && entry["token"].is_string()) {
                hubOptions.trustedTokens.push_back(entry["token"].get<std::string>());
            }
        }
        hubOptions.pcId   = "dev-console";
        hubOptions.pcName = computerName(); // 手机上显示"已连接 <计算机名>"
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
        if (!options_.token.empty()) {
            std::cerr << "listening on " << nl::link::toUri(started.value()) << " token " << options_.token << '\n';
        }
        emit({{"event", "listening"}, {"endpoint", nl::link::toUri(started.value())}, {"trusted_devices", trusted_.size()}});
        if (options_.pair) {
            startPairing(started.value());
        }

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
    /** 打开配对窗口：6 位配对码 + 二维码（一次性令牌），成功后保存发放的长期凭据。 */
    void startPairing(const nl::link::Endpoint& listening) {
        const auto code = randomCode();
        const auto oneTime = randomHex(8);
        const auto port = std::to_string(listening.port);
        std::vector<std::string> hosts;
        if (listening.host == "0.0.0.0") {
            hosts = lanAddresses();
        } else if (listening.host != "127.0.0.1") {
            hosts.push_back(listening.host);
        }
        hosts.push_back("10.0.2.2"); // Android Studio 模拟器访问宿主机的地址（宿主回环）
        std::string uri = "netherlink://pair?v=1";
        for (const auto& host : hosts) {
            uri += "&ep=nl%2Btcp://" + host + ":" + port;
        }
        uri += "&ot=" + oneTime;
        const auto address = hosts.front() + ":" + port;

        auto opened = std::make_shared<std::promise<nl::Result<void>>>();
        asio::post(io_, [this, code, oneTime, opened] {
            hub_->setOnPaired([this](const json& device, const std::string& token) {
                trusted_.push_back({{"token", token}, {"device_id", device.value("id", "")},
                                    {"name", device.value("name", "")},
                                    {"paired_at", std::chrono::duration_cast<std::chrono::seconds>(
                                                      std::chrono::system_clock::now().time_since_epoch()).count()}});
                saveStore(storePath_, trusted_);
                emit({{"event", "paired"}, {"device", device}, {"store", storePath_.string()}});
                updateWindow(nl::ui::PairingState::paired, device.value("name", ""));
            });
            hub_->setOnPairingClosed([this](const std::string& reason) {
                emit({{"event", "pairing_closed"}, {"reason", reason}});
                if (reason != "paired") {
                    updateWindow(nl::ui::PairingState::expired, "");
                }
            });
            nl::host::PairingOffer offer;
            offer.code         = code;
            offer.oneTimeToken = oneTime;
            opened->set_value(hub_->openPairing(offer));
        });
        auto result = opened->get_future().get();
        if (!result) {
            emit({{"event", "pairing_failed"}, {"error", errorJson(result.error())}});
            return;
        }
        emit({{"event", "pairing"}, {"code", code}, {"addresses", hosts}, {"port", listening.port}, {"uri", uri},
              {"expires_in_s", 300}});
        std::cerr << "pairing code " << code << " (valid for 5 minutes)\n";
#ifdef _WIN32
        view_.pcName    = computerName();
        view_.address   = address;
        view_.code      = code;
        view_.pairUri   = uri;
        view_.remaining = std::chrono::seconds(300);
        auto window = nl::ui::PairingWindow::open(view_, nl::ui::Theme::system, [this] {
            asio::post(io_, [this] { hub_->closePairing(); });
        });
        if (window) {
            window_ = std::move(window).value();
        } else {
            emit({{"event", "pairing_window_unavailable"}, {"error", errorJson(window.error())}});
        }
#endif
    }

    void updateWindow([[maybe_unused]] nl::ui::PairingState state, [[maybe_unused]] const std::string& deviceName) {
#ifdef _WIN32
        if (window_) {
            view_.state      = state;
            view_.deviceName = deviceName;
            window_->update(view_);
        }
#endif
    }

    static std::string computerName() {
#ifndef _WIN32
        return "PC";
#else
        wchar_t buffer[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD   size = MAX_COMPUTERNAME_LENGTH + 1;
        if (!GetComputerNameW(buffer, &size)) {
            return "PC";
        }
        const int length = WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(size), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(size), out.data(), length, nullptr, nullptr);
        return out;
#endif
    }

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
    std::filesystem::path                                        storePath_;
    json                                                         trusted_ = json::array();
#ifdef _WIN32
    nl::ui::PairingView                                          view_;
    std::unique_ptr<nl::ui::PairingWindow>                       window_;
#endif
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
            options.listen      = next();
            options.listenGiven = true;
        } else if (arg == "--pair") {
            options.pair = true;
        } else if (arg == "--store") {
            options.store = next();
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
    if (options.pair && !options.listenGiven) {
        options.listen = "nl+tcp://0.0.0.0:47100"; // 局域网与模拟器（10.0.2.2 → 宿主回环）都可达
    }
    if (options.token.empty() && !options.pair) {
        options.token = randomHex(16); // 不配对时沿用开发用的固定令牌
    }
    Console console(std::move(options));
    return console.run();
}
