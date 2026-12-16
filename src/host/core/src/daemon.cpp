#include "netherlink/host/daemon.hpp"

#include "netherlink/host/control.hpp"
#include "netherlink/host/device_hub.hpp"
#include "netherlink/host/local_machine.hpp"
#include "netherlink/link/transport_registry.hpp"

#include <asio.hpp>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <list>
#include <map>
#include <regex>
#include <sstream>
#include <utility>

namespace nl::host {

namespace {

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr auto kStatusTimeout   = std::chrono::seconds(10);
constexpr auto kLogPollInterval = std::chrono::milliseconds(300);
constexpr auto kLogPollTimeout  = std::chrono::seconds(10);
constexpr std::int64_t kMaxWaitMs = 24LL * 3600 * 1000;

std::string pathText(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

fs::path pathFromUtf8(const std::string& text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

std::int64_t unixMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

json readJsonFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return nullptr;
    }
    std::stringstream text;
    text << in.rdbuf();
    return json::parse(text.str(), nullptr, false);
}

bool writeJsonFile(const fs::path& path, const json& value) {
    std::error_code ignored;
    fs::create_directories(path.parent_path(), ignored);
    const auto temp = fs::path(path).concat(".tmp");
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out << value.dump(2, ' ', false, json::error_handler_t::replace);
    }
    std::error_code error;
    fs::rename(temp, path, error);
    return !error;
}

std::chrono::milliseconds timeoutParam(const json& params, const std::int64_t fallback) {
    const auto found = params.find("timeout_ms");
    if (found == params.end() || !found->is_number_integer()) {
        return std::chrono::milliseconds(fallback);
    }
    return std::chrono::milliseconds(std::clamp<std::int64_t>(found->get<std::int64_t>(), 1, kMaxWaitMs));
}

bool livePhase(const std::string& phase) {
    return phase == "launching" || phase == "loading" || phase == "in_world" || phase == "reattaching";
}

struct DeviceRecord {
    std::string  id;
    std::string  name;
    bool         online = false;
    bool         paired = false;
    json         link   = json::object(); // DeviceHub 中的连接描述
    json         state  = json::object(); // 手机推送的 agent.state：{game, runtime, readiness}
    std::int64_t stateAt = 0;
};

struct Waiter {
    std::string                         device;   // 选择器；为空表示唯一在线的那台
    std::string                         kind;     // device | process | world | exited
    std::string                         session;  // 可选：只认这个会话
    std::optional<std::int64_t>         afterEpoch;
    std::shared_ptr<asio::steady_timer> timer;
    ControlRespond                      respond;
};

class DaemonImpl final : public Daemon {
public:
    explicit DaemonImpl(DaemonOptions options)
        : options_(std::move(options)), work_(asio::make_work_guard(io_)), idleTimer_(io_),
          registry_(link::makeDefaultTransportRegistry(io_)) {}

    ~DaemonImpl() override {
        if (hub_) {
            hub_->stop();
        }
    }

    Result<void> start() override {
        std::error_code ignored;
        fs::create_directories(options_.home, ignored);
        log("starting " + options_.version + " in " + pathText(options_.home));
        loadTrusted();
        token_ = randomHex(16);

        DeviceHubOptions hubOptions;
        hubOptions.listen        = options_.listen;
        hubOptions.pcId          = pcId();
        hubOptions.pcName        = computerName();
        for (const auto& item : trusted_) {
            hubOptions.trustedTokens.push_back(item.value("token", ""));
        }
        hub_ = DeviceHub::create(io_, registry_, std::move(hubOptions));
        hub_->setOnDeviceOnline([this](const json& device) { onDeviceOnline(device); });
        hub_->setOnDeviceOffline([this](const std::string& id) { onDeviceOffline(id); });
        hub_->setOnDeviceNotification([this](const std::string& id, const std::string& method, const json& params) {
            if (method == "agent.state" && params.is_object()) {
                updateState(id, params);
            }
        });
        hub_->setOnPaired([this](const json& device, const std::string& token) { onPaired(device, token); });
        hub_->setOnPairingClosed([this](const std::string& reason) {
            log("pairing closed: " + reason);
            if (reason != "paired" && options_.onPairingUpdated) {
                options_.onPairingUpdated(reason, {});
            }
        });
        auto listened = hub_->start();
        if (!listened) {
            log("cannot listen for devices: " + listened.error().message);
            auto error = std::move(listened).error();
            error.hint = "Another program (for example nl_link_console) may be using " + link::toUri(options_.listen);
            return error;
        }
        endpoint_ = listened.value();

        auto control = ControlServer::start(io_, options_.controlPort, token_,
                                            [this](const std::string& method, const json& params, ControlRespond respond) {
                                                lastCall_ = Clock::now();
                                                dispatch(method, params, std::move(respond));
                                            });
        if (!control) {
            log("cannot listen for nlk: " + control.error().message);
            return std::move(control).error();
        }
        control_ = std::move(control).value();
        startedAt_ = unixMillis();
        lastCall_  = Clock::now();
        if (!writeJsonFile(infoPath(), {{"pid", currentProcessId()}, {"port", control_->port()}, {"token", token_},
                                        {"version", options_.version}, {"started_at", startedAt_}})) {
            return makeError(ErrorCode::daemon_unavailable, "Cannot write " + pathText(infoPath()));
        }
        log("listening for devices on " + link::toUri(endpoint_) + ", nlk on 127.0.0.1:" + std::to_string(control_->port()));
        scheduleIdleCheck();
        return {};
    }

    void run() override {
        io_.run();
        // 只删除自己写的 daemon.json（新的 daemon 可能已经接管）
        if (const auto current = readDaemonInfo(options_.home); current && current->token == token_) {
            std::error_code ignored;
            fs::remove(infoPath(), ignored);
        }
        log("stopped");
    }

    void stopAsync() override {
        asio::post(io_, [this] { shutdown(); });
    }

    void cancelPairing() override {
        asio::post(io_, [this] { hub_->closePairing(); });
    }

    [[nodiscard]] DaemonInfo info() const override {
        return {currentProcessId(), control_ ? control_->port() : std::uint16_t{0}, token_, options_.version};
    }

private:
    // ---- 文件 ------------------------------------------------------------------

    fs::path infoPath() const { return options_.home / "daemon.json"; }
    fs::path trustedPath() const { return options_.home / "trusted.json"; }

    void log(const std::string& line) {
        std::ofstream out(options_.home / "daemon.log", std::ios::app | std::ios::binary);
        const auto now  = std::time(nullptr);
        std::tm    local{};
#ifdef _WIN32
        localtime_s(&local, &now);
#else
        localtime_r(&now, &local);
#endif
        out << std::put_time(&local, "%Y-%m-%d %H:%M:%S") << " [" << currentProcessId() << "] " << line << '\n';
    }

    std::string pcId() {
        const auto path  = options_.home / "pc.json";
        auto       value = readJsonFile(path);
        if (value.is_object() && value.value("id", "").size() >= 16) {
            return value.at("id").get<std::string>();
        }
        const auto id = randomHex(12);
        writeJsonFile(path, {{"id", id}});
        return id;
    }

    void loadTrusted() {
        trusted_.clear();
        const auto value = readJsonFile(trustedPath());
        if (value.is_array()) {
            for (const auto& item : value) {
                if (item.is_object() && !item.value("token", "").empty()) {
                    trusted_.push_back(item);
                }
            }
        }
        for (const auto& item : trusted_) {
            auto& record  = records_[item.value("device_id", "")];
            record.id     = item.value("device_id", "");
            record.name   = item.value("name", "");
            record.paired = true;
        }
        records_.erase("");
    }

    // ---- 设备事件 --------------------------------------------------------------

    void onDeviceOnline(const json& device) {
        const auto id  = device.value("id", "");
        auto&      record = records_[id];
        record.id     = id;
        record.name   = device.value("name", id);
        record.online = true;
        record.link   = device;
        record.paired = record.paired || isTrustedDevice(id);
        log("device online: " + record.name + " (" + id + ")");
        evaluateWaiters();
        // 读一次完整状态（之后靠手机推送的 agent.state 更新）
        hub_->request(id, "agent.status", json::object(), kStatusTimeout, [this, id](Result<json> result) {
            if (result && result.value().contains("state") && result.value().at("state").is_object()) {
                updateState(id, result.value().at("state"));
            }
        });
    }

    void onDeviceOffline(const std::string& id) {
        if (const auto found = records_.find(id); found != records_.end()) {
            found->second.online = false;
            log("device offline: " + found->second.name);
        }
        evaluateWaiters();
    }

    void updateState(const std::string& id, const json& state) {
        auto& record   = records_[id];
        record.id      = id;
        record.state   = state;
        record.stateAt = unixMillis();
        evaluateWaiters();
    }

    void onPaired(const json& device, const std::string& token) {
        const auto id = device.value("id", "");
        std::erase_if(trusted_, [&id](const json& item) { return item.value("device_id", "") == id; });
        trusted_.push_back({{"token", token}, {"device_id", id}, {"name", device.value("name", "")}, {"paired_at", unixMillis() / 1000}});
        writeJsonFile(trustedPath(), trusted_);
        records_[id].paired = true;
        log("paired: " + device.value("name", id));
        if (options_.onPairingUpdated) {
            options_.onPairingUpdated("paired", device.value("name", ""));
        }
    }

    bool isTrustedDevice(const std::string& id) const {
        return std::any_of(trusted_.begin(), trusted_.end(), [&id](const json& item) { return item.value("device_id", "") == id; });
    }

    // ---- 设备选择 --------------------------------------------------------------

    // 选择器：设备 ID 或名称；为空表示唯一在线的那台。
    Result<DeviceRecord*> resolveOnline(const std::string& selector) {
        std::vector<DeviceRecord*> online;
        std::vector<DeviceRecord*> known;
        for (auto& [id, record] : records_) {
            const bool matches = selector.empty() || record.id == selector || record.name == selector;
            if (!matches) {
                continue;
            }
            known.push_back(&record);
            if (record.online) {
                online.push_back(&record);
            }
        }
        if (online.size() == 1) {
            return online.front();
        }
        if (online.size() > 1) {
            std::string names;
            for (const auto* record : online) {
                names += (names.empty() ? "" : ", ") + record->name + " (" + record->id + ")";
            }
            return makeError(ErrorCode::invalid_argument, "More than one phone is online: " + names,
                             "Pick one with -d <name or id>");
        }
        if (!selector.empty() && known.empty()) {
            return makeError(ErrorCode::invalid_argument, "No paired phone matches '" + selector + "'", "Run `nlk devices`");
        }
        return makeError(ErrorCode::device_offline, "The phone is not connected", "");
    }

    bool anyPaired() const {
        return !trusted_.empty();
    }

    // 设备不可用时的失败：没有配对过 → 需要用户介入；配对过但不在线 → 链路不可用。
    ControlResponse unavailable(const Error& error) {
        if (error.code == ErrorCode::device_offline && !anyPaired()) {
            return controlFail(makeError(ErrorCode::needs_user_action, "No phone is paired with this PC"), nullptr,
                               "nlk pair", {"在手机上安装并打开 NetherLink", "让我在电脑上发起配对（nlk pair），然后按电脑上弹出的窗口扫码或输入配对码"});
        }
        if (error.code == ErrorCode::device_offline) {
            auto offline      = error;
            offline.retryable = true;
            offline.hint      = "The phone reconnects by itself within about 10 seconds once NetherLink is running and on the same network";
            return controlFail(std::move(offline), nullptr, "nlk wait device --timeout 60");
        }
        return controlFail(error);
    }

    // ---- 控制方法 --------------------------------------------------------------

    void dispatch(const std::string& method, const json& params, ControlRespond respond) {
        const auto device = params.value("device", "");
        if (method == "daemon.status") {
            respond(controlOk({{"version", options_.version}, {"pid", currentProcessId()}, {"home", pathText(options_.home)},
                               {"listen", link::toUri(endpoint_)}, {"started_at", startedAt_},
                               {"devices", listDevices()}, {"hub", hub_->status()}}));
        } else if (method == "daemon.stop") {
            respond(controlOk({{"stopping", true}}));
            asio::post(io_, [this] { shutdown(); });
        } else if (method == "devices") {
            respond(controlOk({{"devices", listDevices()}}));
        } else if (method == "device.state") {
            auto target = resolveForState(device);
            if (!target) {
                respond(unavailable(target.error()));
                return;
            }
            respond(controlOk(describe(*target.value())));
        } else if (method == "device.call") {
            call(device, params, std::move(respond));
        } else if (method == "device.wait") {
            wait(device, params, std::move(respond));
        } else if (method == "logs.wait") {
            waitLogs(device, params, std::move(respond));
        } else if (method == "pair.open") {
            openPairing(std::move(respond));
        } else if (method == "pair.cancel") {
            hub_->closePairing();
            respond(controlOk({{"cancelled", true}}));
        } else {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "Unknown daemon method '" + method + "'")));
        }
    }

    // device.state 也接受离线的已配对设备（显示最后已知状态）。
    Result<DeviceRecord*> resolveForState(const std::string& selector) {
        auto online = resolveOnline(selector);
        if (online || online.error().code != ErrorCode::device_offline) {
            return online;
        }
        DeviceRecord* latest = nullptr;
        for (auto& [id, record] : records_) {
            if ((selector.empty() || record.id == selector || record.name == selector)
                && (latest == nullptr || record.stateAt > latest->stateAt)) {
                latest = &record;
            }
        }
        if (latest != nullptr && latest->stateAt > 0) {
            return latest;
        }
        return online;
    }

    json describe(const DeviceRecord& record) const {
        return {{"device", {{"id", record.id}, {"name", record.name}, {"online", record.online}, {"paired", record.paired},
                            {"link", record.link}}},
                {"state", record.state}, {"state_at", record.stateAt}};
    }

    json listDevices() const {
        json list = json::array();
        for (const auto& [id, record] : records_) {
            const auto game = record.state.value("game", json::object());
            list.push_back({{"id", record.id}, {"name", record.name}, {"online", record.online}, {"paired", record.paired},
                            {"agent_version", record.link.value("agent_version", "")},
                            {"remote", record.link.value("remote", "")}, {"rtt_ms", record.link.value("rtt_ms", json(nullptr))},
                            {"game", {{"phase", game.value("phase", "none")}, {"session", game.value("session", json(nullptr))},
                                      {"world_id", game.value("world_id", json(nullptr))}, {"world_epoch", game.value("world_epoch", 0)}}}});
        }
        return list;
    }

    void call(const std::string& device, const json& params, ControlRespond respond) {
        const auto method = params.value("method", "");
        if (method.empty()) {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "device.call needs a method")));
            return;
        }
        auto target = resolveOnline(device);
        if (!target) {
            respond(unavailable(target.error()));
            return;
        }
        hub_->request(target.value()->id, method, params.value("params", json::object()), timeoutParam(params, 30'000),
                      [respond = std::move(respond)](Result<json> result) {
                          respond(result ? controlOk(std::move(result).value()) : controlFail(std::move(result).error()));
                      });
    }

    // ---- 等待状态 --------------------------------------------------------------

    void wait(const std::string& device, const json& params, ControlRespond respond) {
        const auto kind = params.value("state", "");
        if (kind != "device" && kind != "process" && kind != "world" && kind != "exited") {
            respond(controlFail(makeError(ErrorCode::invalid_argument, "state must be device, process, world or exited")));
            return;
        }
        // 没有配对过任何手机：等下去也不会有设备上线，除非配对窗口正开着（例如 nlk pair 之后的 wait device）
        const bool pairingOpen = hub_->status().value("pairing", json::object()).value("open", false);
        if (!anyPaired() && !pairingOpen && !resolveOnline(device)) {
            respond(unavailable(makeError(ErrorCode::device_offline, "The phone is not connected")));
            return;
        }
        auto waiter     = std::make_shared<Waiter>();
        waiter->device  = device;
        waiter->kind    = kind;
        waiter->session = params.value("session", "");
        if (params.contains("after_epoch") && params.at("after_epoch").is_number_integer()) {
            waiter->afterEpoch = params.at("after_epoch").get<std::int64_t>();
        }
        waiter->respond = std::move(respond);
        waiter->timer   = std::make_shared<asio::steady_timer>(io_);
        waiter->timer->expires_after(timeoutParam(params, 90'000));
        waiters_.push_back(waiter);
        waiter->timer->async_wait([this, weak = std::weak_ptr<Waiter>(waiter)](const asio::error_code& error) {
            auto self = weak.lock();
            if (error || !self) {
                return;
            }
            finishWaiter(self, timeoutFailure(*self));
        });
        evaluateWaiters();
    }

    ControlResponse timeoutFailure(const Waiter& waiter) {
        auto  target = resolveForState(waiter.device);
        json  data   = target ? describe(*target.value()) : json(nullptr);
        Error error  = makeError(ErrorCode::timeout, "Timed out waiting for state '" + waiter.kind + "'");
        error.retryable = true;
        return controlFail(std::move(error), std::move(data));
    }

    // 返回 nullopt 表示还要继续等。
    std::optional<ControlResponse> check(const Waiter& waiter) {
        auto target = resolveOnline(waiter.device);
        if (!target) {
            if (target.error().code == ErrorCode::invalid_argument) {
                return controlFail(target.error()); // 选择器有歧义或无匹配：等下去也没用
            }
            return std::nullopt; // 离线：手机会自己重连
        }
        const auto& record = *target.value();
        if (waiter.kind == "device") {
            return controlOk(describe(record));
        }
        if (record.stateAt == 0) {
            return std::nullopt; // 刚上线，完整状态还没读到
        }
        const auto game    = record.state.value("game", json::object());
        const auto phase   = game.value("phase", "none");
        const auto session = game.value("session", "");
        const auto epoch   = game.value("world_epoch", std::int64_t{0});
        const bool sameSession = waiter.session.empty() || session == waiter.session;
        if (waiter.kind == "exited") {
            return !sameSession || !livePhase(phase) ? std::optional(controlOk(describe(record))) : std::nullopt;
        }
        if (!sameSession) {
            return std::nullopt; // 新会话的第一份状态还没推上来
        }
        if (!livePhase(phase)) {
            // 等进程或世界时游戏已经结束：立即失败，带上退出原因
            if (phase == "exited" || !waiter.session.empty()) {
                auto exit = game.value("exit", json::object());
                return controlFail(makeError(ErrorCode::game_not_running,
                                             "The game exited: " + exit.value("reason", std::string("unknown"))
                                                 + (exit.contains("message") ? " (" + exit.value("message", "") + ")" : "")),
                                   describe(record));
            }
            return std::nullopt;
        }
        if (waiter.kind == "process") {
            return phase == "loading" || phase == "in_world" ? std::optional(controlOk(describe(record))) : std::nullopt;
        }
        const bool epochOk = !waiter.afterEpoch || epoch > *waiter.afterEpoch;
        return phase == "in_world" && epochOk ? std::optional(controlOk(describe(record))) : std::nullopt;
    }

    void evaluateWaiters() {
        auto snapshot = waiters_; // finishWaiter 会修改列表
        for (const auto& waiter : snapshot) {
            if (auto outcome = check(*waiter)) {
                finishWaiter(waiter, std::move(*outcome));
            }
        }
    }

    void finishWaiter(const std::shared_ptr<Waiter>& waiter, ControlResponse response) {
        const auto found = std::find(waiters_.begin(), waiters_.end(), waiter);
        if (found == waiters_.end()) {
            return;
        }
        waiters_.erase(found);
        waiter->timer->cancel();
        waiter->respond(std::move(response));
    }

    // ---- 日志：等到匹配的行 ------------------------------------------------------

    struct LogWait {
        std::string                         device;
        std::regex                          pattern;
        std::uint64_t                       after = 0;
        Clock::time_point                   deadline;
        std::shared_ptr<asio::steady_timer> timer;
        ControlRespond                      respond;
        json                                scanned = json::array(); // 等待期间读到的行（只保留最后 30 行）
    };

    void waitLogs(const std::string& device, const json& params, ControlRespond respond) {
        auto wait = std::make_shared<LogWait>();
        try {
            wait->pattern = std::regex(params.value("regex", ""), std::regex::ECMAScript);
        } catch (const std::regex_error& error) {
            respond(controlFail(makeError(ErrorCode::invalid_argument, std::string("Invalid regular expression: ") + error.what())));
            return;
        }
        wait->device   = device;
        wait->after    = params.value("after", std::uint64_t{0});
        wait->deadline = Clock::now() + timeoutParam(params, 30'000);
        wait->timer    = std::make_shared<asio::steady_timer>(io_);
        wait->respond  = std::move(respond);
        pollLogs(wait);
    }

    void pollLogs(const std::shared_ptr<LogWait>& wait) {
        auto target = resolveOnline(wait->device);
        if (!target) {
            if (target.error().code != ErrorCode::device_offline || Clock::now() >= wait->deadline) {
                wait->respond(unavailable(target.error()));
                return;
            }
            scheduleLogPoll(wait);
            return;
        }
        hub_->request(target.value()->id, "logs", {{"after", wait->after}, {"limit", 1000}}, kLogPollTimeout,
                      [this, wait](Result<json> result) {
                          if (!result) {
                              if (Clock::now() >= wait->deadline) {
                                  wait->respond(controlFail(std::move(result).error()));
                              } else {
                                  scheduleLogPoll(wait);
                              }
                              return;
                          }
                          const auto& value = result.value();
                          for (const auto& line : value.value("lines", json::array())) {
                              wait->scanned.push_back(line);
                              if (std::regex_search(line.value("text", ""), wait->pattern)) {
                                  wait->respond(controlOk({{"matched", true}, {"line", line},
                                                           {"next", line.value("seq", wait->after)}}));
                                  return;
                              }
                          }
                          wait->after = value.value("next", wait->after);
                          // 超时时只带回最后 30 行：够看出卡在哪，又不会把 agent 的上下文塞满
                          if (wait->scanned.size() > 30) {
                              wait->scanned.erase(wait->scanned.begin(), wait->scanned.end() - 30);
                          }
                          if (Clock::now() >= wait->deadline) {
                              Error error     = makeError(ErrorCode::timeout, "No log line matched before the timeout");
                              error.retryable = true;
                              wait->respond(controlFail(std::move(error), {{"matched", false}, {"next", wait->after},
                                                                           {"recent", wait->scanned}}));
                              return;
                          }
                          scheduleLogPoll(wait);
                      });
    }

    void scheduleLogPoll(const std::shared_ptr<LogWait>& wait) {
        wait->timer->expires_after(kLogPollInterval);
        wait->timer->async_wait([this, wait](const asio::error_code& error) {
            if (!error) {
                pollLogs(wait);
            }
        });
    }

    // ---- 配对 ------------------------------------------------------------------

    void openPairing(ControlRespond respond) {
        PairingOffer offer;
        offer.code         = randomPairingCode();
        offer.oneTimeToken = randomHex(8);
        if (auto opened = hub_->openPairing(offer); !opened) {
            respond(controlFail(std::move(opened).error()));
            return;
        }
        const auto port = std::to_string(endpoint_.port);
        std::vector<std::string> hosts;
        if (endpoint_.host == "0.0.0.0") {
            hosts = lanAddresses();
        } else if (endpoint_.host != "127.0.0.1") {
            hosts.push_back(endpoint_.host);
        }
        hosts.push_back("10.0.2.2"); // Android Studio 模拟器访问宿主机的地址
        std::string uri = "netherlink://pair?v=1";
        for (const auto& host : hosts) {
            uri += "&ep=nl%2Btcp://" + host + ":" + port;
        }
        uri += "&ot=" + offer.oneTimeToken;
        json pairing{{"code", offer.code}, {"uri", uri}, {"address", hosts.front() + ":" + port}, {"addresses", hosts},
                     {"pc_name", computerName()}, {"expires_in_s", offer.duration.count()}};
        log("pairing window opened");
        if (options_.onPairingOpened) {
            options_.onPairingOpened(pairing);
        }
        respond(controlOk(std::move(pairing)));
    }

    // ---- 生命周期 ----------------------------------------------------------------

    void scheduleIdleCheck() {
        idleTimer_.expires_after(std::chrono::seconds(60));
        idleTimer_.async_wait([this](const asio::error_code& error) {
            if (error) {
                return;
            }
            const bool anyOnline = std::any_of(records_.begin(), records_.end(), [](const auto& item) { return item.second.online; });
            if (!anyPaired() && !anyOnline && Clock::now() - lastCall_ > options_.idleExit) {
                log("idle without paired phones, exiting");
                shutdown();
                return;
            }
            scheduleIdleCheck();
        });
    }

    void shutdown() {
        if (stopped_) {
            return;
        }
        stopped_ = true;
        for (auto& waiter : std::list<std::shared_ptr<Waiter>>(waiters_.begin(), waiters_.end())) {
            finishWaiter(waiter, controlFail(makeError(ErrorCode::daemon_unavailable, "The daemon is stopping")));
        }
        idleTimer_.cancel();
        if (control_) {
            control_->stop();
        }
        if (hub_) {
            hub_->stop();
        }
        // 留一点时间把最后的回复写出去
        auto timer = std::make_shared<asio::steady_timer>(io_, std::chrono::milliseconds(200));
        timer->async_wait([this, timer](const asio::error_code&) {
            work_.reset();
            io_.stop();
        });
    }

    DaemonOptions                                            options_;
    asio::io_context                                         io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    asio::steady_timer                                       idleTimer_;
    link::TransportRegistry                                  registry_;
    std::shared_ptr<DeviceHub>                               hub_;
    std::shared_ptr<ControlServer>                           control_;
    link::Endpoint                                           endpoint_;
    std::string                                              token_;
    std::vector<json>                                        trusted_;
    std::map<std::string, DeviceRecord>                      records_;
    std::vector<std::shared_ptr<Waiter>>                     waiters_;
    Clock::time_point                                        lastCall_{};
    std::int64_t                                             startedAt_ = 0;
    bool                                                     stopped_   = false;
};

} // namespace

std::unique_ptr<Daemon> Daemon::create(DaemonOptions options) {
    return std::make_unique<DaemonImpl>(std::move(options));
}

fs::path defaultHome(const std::function<std::optional<std::string>(std::string_view)>& env) {
    if (env) {
        if (const auto home = env("NLK_HOME"); home && !home->empty()) {
            return pathFromUtf8(*home);
        }
#ifdef _WIN32
        if (const auto local = env("LOCALAPPDATA"); local && !local->empty()) {
            return pathFromUtf8(*local) / "NetherLink";
        }
#else
        if (const auto home = env("HOME"); home && !home->empty()) {
            return pathFromUtf8(*home) / ".local" / "share" / "netherlink";
        }
#endif
    }
    return fs::temp_directory_path() / "NetherLink";
}

std::optional<DaemonInfo> readDaemonInfo(const fs::path& home) {
    const auto value = readJsonFile(home / "daemon.json");
    if (!value.is_object() || !value.value("port", json()).is_number_integer()) {
        return std::nullopt;
    }
    DaemonInfo info;
    info.pid     = value.value("pid", 0);
    info.port    = static_cast<std::uint16_t>(value.value("port", 0));
    info.token   = value.value("token", "");
    info.version = value.value("version", "");
    return info;
}

} // namespace nl::host
