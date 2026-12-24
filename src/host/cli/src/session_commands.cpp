// 需要 daemon 的命令（design.md §4.3）：daemon / devices / pair / launch / stop / wait / status / exec / logs / call。
// 每个命令都是一次性的：经本机控制通道问 daemon，阻塞到完成或超时，输出一个 JSON。

#include "session_commands.hpp"
#include "profile.hpp"
#include "automation.hpp"

#include "daemon_client.hpp"
#include "log_output.hpp"
#include "number.hpp"
#include "output.hpp"

#include "netherlink/common/bytes.hpp"
#include "netherlink/common/file_tree.hpp"
#include "netherlink/host/adb.hpp"
#include "netherlink/host/log_filter.hpp"
#include "netherlink/host/local_machine.hpp"
#include "netherlink/host/mcdev_project.hpp"
#include "netherlink/host/mod_sync.hpp"

#include <optional>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace nl::cli {

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;
using std::chrono::milliseconds;

// 等待类调用比它们的 timeout_ms 多留的余量（daemon 先超时并给出当前状态）
constexpr auto kSlack = 10s;

Result<milliseconds> timeoutArg(const ParsedArgs& args, const int defaultSeconds) {
    const auto text = args.value("timeout");
    if (!text) {
        return milliseconds(defaultSeconds * 1000LL);
    }
    double seconds = 0;
    if (!parseNumber(*text, seconds) || seconds <= 0 || seconds > 86400) {
        return makeError(ErrorCode::invalid_argument, "--timeout must be a number of seconds between 0 and 86400");
    }
    return milliseconds(static_cast<std::int64_t>(seconds * 1000));
}

Result<std::int64_t> integerArg(const ParsedArgs& args, const std::string_view name, const std::int64_t fallback) {
    const auto text = args.value(name);
    if (!text) {
        return fallback;
    }
    std::int64_t value = 0;
    if (!parseNumber(*text, value) || value < 0) {
        return makeError(ErrorCode::invalid_argument, "--" + std::string(name) + " must be a non-negative integer");
    }
    return value;
}

std::string deviceArg(const ParsedArgs& args) {
    return args.value("device").value_or("");
}

std::string shellQuote(const std::string& text) {
#ifndef _WIN32
    return host::adb::shellQuote(text);
#else
    std::string quoted = "\"";
    for (const char c : text) {
        if (c == '"') {
            quoted += "\\\"";
        } else {
            quoted += c;
        }
    }
    return quoted + "\"";
#endif
}

// daemon 的失败 → 命令的失败（保留 then / user_steps / data）。
CommandOutcome failed(const host::ControlResponse& response, std::string then = {}) {
    CommandOutcome outcome;
    outcome.failure         = response.failure.error;
    outcome.details.then    = response.failure.then.empty() ? std::move(then) : response.failure.then;
    outcome.details.userSteps = response.failure.userSteps;
    outcome.details.data    = response.failure.data;
    return outcome;
}

// 当前状态的摘要：给 launch / wait / stop 的结果用。
json summarize(const json& state) {
    const auto device = state.value("device", json::object());
    const auto game   = state.value("state", json::object()).value("game", json::object());
    json summary{
        {"device", {{"id", device.value("id", "")}, {"name", device.value("name", "")}, {"online", device.value("online", false)}}},
        {"phase", game.value("phase", "none")},
        {"session", game.value("session", json(nullptr))},
        {"world_id", game.value("world_id", json(nullptr))},
        {"world_name", game.value("world_name", json(nullptr))},
        {"world_epoch", game.value("world_epoch", 0)},
    };
    if (game.contains("exit") && !game.at("exit").is_null()) {
        summary["exit"] = game.at("exit");
    }
    return summary;
}

std::string pairingNotice(const std::string& code, const json& data) {
#ifdef _WIN32
    (void)data;
    return "A pairing window is open on the PC screen (code " + code + ")";
#else
    return "Pairing code " + code + " at " + data.value("address", "") +
           " (valid for " + std::to_string(data.value("expires_in_s", 300)) + " seconds)";
#endif
}

std::string waitPairCommand(const ParsedArgs* args = nullptr) {
    std::string command = "nlk pair";
    if (args != nullptr && args->has("usb")) {
        command += " --usb";
        if (const auto serial = args->value("serial")) {
            command += " --serial " + shellQuote(*serial);
        }
    }
    command += " --wait";
    return command;
}

CommandOutcome ephemeralPairingBlocked(const DaemonConnection& daemon, const std::string& waitCommand) {
    stopEphemeralDaemon(daemon);
    CommandOutcome outcome;
    outcome.failure = makeError(
        ErrorCode::daemon_unavailable,
        "Cannot keep the pairing window open after this command exits because the caller's "
        "Windows Job Object prevents the nlk daemon from detaching",
        "Start `nlk daemon run` as a persistent background/daemon process (or run `nlk daemon start` in a standalone "
        "terminal) and retry, or run `" + waitCommand + "` so the pairing window stays open until pairing finishes"
    );
    outcome.details.then = waitCommand;
    return outcome;
}

// 由 daemon 维护配对状态；没有桌面窗口的平台由前台 CLI 展示二维码。
CommandOutcome needsPairing(
    const DaemonConnection& daemon, const std::string& rerun, json params = json::object(),
    const std::string& waitCommand = "nlk pair --wait"
) {
    if (daemon.ephemeral) {
        return ephemeralPairingBlocked(daemon, waitCommand);
    }
    // USB 配对时 daemon 要先跑几次 adb（第一次还会拉起 adb server），多给些时间
    const auto opened = callDaemon(daemon, "pair.open", std::move(params), 60s);
    CommandOutcome outcome;
    if (!opened.ok) {
        return failed(opened);
    }
    const auto code = opened.result.value("code", "");
    outcome.failure = makeError(ErrorCode::needs_user_action, "No phone is paired with this PC. " + pairingNotice(code, opened.result));
    outcome.details.userSteps = {
#ifdef _WIN32
        "在手机上打开 NetherLink，点“扫码连接”，扫描电脑屏幕上弹出窗口里的二维码",
        "无法扫码时（例如在模拟器里）点“输入配对码”，输入 " + code,
#else
        "在手机上打开 NetherLink，扫描终端二维码，或点“输入配对码”输入 " + code,
        "若未自动找到电脑，请手动填写地址 " + opened.result.value("address", ""),
#endif
    };
    outcome.details.then = "nlk wait device --timeout 300 && " + rerun;
    outcome.details.data = opened.result;
    return outcome;
}

bool wantsPairing(const host::ControlResponse& response) {
    return !response.ok && response.failure.error.code == ErrorCode::needs_user_action && response.failure.then == "nlk pair";
}

// 等手机在线（daemon 刚拉起时手机最多要 10 秒才重新拨入）。
host::ControlResponse waitDevice(const DaemonConnection& daemon, const std::string& device, const milliseconds timeout) {
    return callDaemon(daemon, "device.wait", {{"device", device}, {"state", "device"}, {"timeout_ms", timeout.count()}}, timeout + kSlack);
}

host::ControlResponse deviceCall(
    const DaemonConnection& daemon, const std::string& device, const std::string& method, json params, const milliseconds timeout
) {
    return callDaemon(daemon, "device.call",
                      {{"device", device}, {"method", method}, {"params", std::move(params)}, {"timeout_ms", timeout.count()}},
                      timeout + kSlack);
}

std::string commandLine(const std::string& command, const ParsedArgs& args) {
    std::string line = "nlk " + command;
    for (const auto& [name, values] : args.options) {
        if (name == "json") {
            continue;
        }
        for (const auto& value : values) {
            line += " --" + name + (value.empty() ? "" : " " + shellQuote(value));
        }
    }
    for (const auto& positional : args.positionals) {
        line += " " + shellQuote(positional);
    }
    return line;
}

// ---- daemon / devices / pair -----------------------------------------------

Result<CommandOutcome> runDaemon(const ParsedArgs& args, Context& context) {
    const auto action = args.positionals.empty() ? std::string("status") : args.positionals.front();
    CommandOutcome outcome;
    if (action == "run") {
        // 前台运行 daemon（nlk 自动拉起时就是这样启动的），直到被停止
        outcome.exitCode = runDaemonForeground(context, std::cout, std::cerr);
        outcome.data     = {{"stopped", true}};
        return outcome;
    }
    if (action == "start") {
        auto daemon = ensureDaemon(context);
        if (!daemon) {
            return std::move(daemon).error();
        }
        if (daemon.value().ephemeral) {
            stopEphemeralDaemon(daemon.value());
            return makeError(
                ErrorCode::daemon_unavailable,
                "Cannot keep the nlk daemon running after this command exits because the caller's Windows Job Object "
                "prevents child processes from detaching",
                "Run `nlk daemon run` as a persistent background/daemon process, or run `nlk daemon start` from a "
                "standalone terminal"
            );
        }
        outcome.data = {{"running", true}, {"pid", daemon.value().info.pid}, {"port", daemon.value().info.port},
                        {"version", daemon.value().info.version}};
        return outcome;
    }
    auto daemon = ensureDaemon(context, false);
    if (!daemon) {
        outcome.data = {{"running", false}};
        return outcome;
    }
    const auto response = callDaemon(daemon.value(), action == "stop" ? "daemon.stop" : "daemon.status", json::object(), 10s);
    if (!response.ok) {
        return failed(response);
    }
    outcome.data            = response.result;
    outcome.data["running"] = action != "stop";
    return outcome;
}

Result<CommandOutcome> runDevices(const ParsedArgs&, Context& context) {
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto response = callDaemon(daemon.value(), "devices", json::object(), 10s);
    if (!response.ok) {
        return failed(response);
    }
    CommandOutcome outcome;
    outcome.data = response.result;
    return outcome;
}

std::optional<std::filesystem::path> findAdbFor(const Context& context);
std::string                          pathUtf8(const std::filesystem::path& path);

struct UsbPairReport {
    std::vector<std::string> sent;
    std::vector<std::string> problems;
    std::vector<std::string> adbSteps;
    bool                     adbMissing = false;
};

struct WaitPairOptions {
    const ParsedArgs& args;
    const Context&    context;
    milliseconds      timeout;
    std::string       waitCmd;
};

// 配对已关闭或取消时，清除已作废的 uri/code/pairing_id，避免非 Windows 终端打印死二维码或 JSON 泄露作废凭据。
json sanitizeClosedPairingData(const json& data) {
    if (!data.is_object() || !data.contains("usb")) {
        return nullptr;
    }
    return json{{"usb", data.at("usb")}};
}

UsbPairReport inspectUsbPairing(const json& data) {
    UsbPairReport report;
    const auto    usb = data.value("usb", json::object());
    for (const auto& device : usb.value("devices", json::array())) {
        if (device.value("sent", false)) {
            report.sent.push_back(device.value("serial", ""));
            continue;
        }
        std::string detail = device.value("serial", "") + ": " + device.value("error", json("")).get<std::string>();
        if (device.value("state", "") == "unauthorized") {
            detail += "（在手机上允许这台电脑的 USB 调试）";
        }
        report.problems.push_back(std::move(detail));
    }
    if (!usb.value("error", json()).is_null()) {
        report.problems.push_back(usb.at("error").get<std::string>());
    }
    report.adbMissing = usb.value("adb_missing", false);
    for (const auto& step : usb.value("user_steps", json::array())) {
        report.adbSteps.push_back(step.get<std::string>());
    }
    return report;
}

json buildPairParams(const ParsedArgs& args, const Context& context, const bool waitMode) {
    json params = json::object();
    if (!args.has("usb")) {
        return params;
    }
    params["usb"] = true;
    if (waitMode) {
        params["require_usb"] = true;
    }
    if (const auto adb = findAdbFor(context)) {
        params["adb"] = pathUtf8(*adb);
    }
    if (const auto serial = args.value("serial")) {
        params["serial"] = *serial;
    }
    return params;
}

CommandOutcome adbMissingOutcome(
    const UsbPairReport& usb, const std::string& code, const json& data, const bool waitMode, const std::string& waitCmd
) {
    CommandOutcome outcome;
    // 没有 adb：先按步骤装好，再重新运行；非 --wait 模式下配对窗口照样开着，也可以先扫码
    outcome.failure = makeError(
        ErrorCode::needs_user_action,
        "adb was not found, so the pairing request was not sent over USB. "
            + (waitMode ? std::string("Install adb and try again.") : pairingNotice(code, data))
    );
    outcome.details.userSteps = usb.adbSteps;
    if (waitMode) {
        outcome.details.data = sanitizeClosedPairingData(data);
    } else {
        outcome.details.userSteps.push_back("或者先不用数据线：在手机上扫码，或点“输入配对码”输入 " + code);
        outcome.details.data = data;
    }
    outcome.details.then = waitMode ? waitCmd : "nlk pair --usb";
    return outcome;
}

void applyNonWaitUsbDetails(CommandOutcome& outcome, const UsbPairReport& usb, const std::string& code) {
    if (!usb.sent.empty()) {
        std::string serials;
        for (const auto& serial : usb.sent) {
            serials += (serials.empty() ? "" : ", ") + serial;
        }
        outcome.failure->message = "Sent the pairing request over USB to " + serials + "; confirm it on the phone (code " + code + ")";
        outcome.details.userSteps = {
            "在手机上 NetherLink 弹出的对话框里点“确认连接”（还没完成首次设置时，会在“连接电脑”这一步弹出）",
            "没有弹出时：打开 NetherLink 点“输入配对码”，输入 " + code,
        };
        return;
    }
    outcome.failure->message = "Could not send the pairing request over USB"
                             + (usb.problems.empty() ? std::string() : " (" + usb.problems.front() + ")")
                             + ". " + pairingNotice(code, outcome.details.data);
    outcome.details.userSteps.insert(outcome.details.userSteps.begin(),
                                     "用数据线连接手机，打开开发者选项里的“USB 调试”并允许这台电脑，然后重新运行 nlk pair --usb");
}

void emitWaitPairPrompt(const Context& context, const UsbPairReport& usb, const std::string& code, const json& data) {
    if (context.json) {
        return;
    }
    if (!usb.sent.empty()) {
        std::cerr << "Sent pairing request over USB (code " << code << "); waiting for phone confirmation...\n";
        std::cerr.flush();
        return;
    }
    if (!usb.problems.empty()) {
        std::cerr << "nlk: warning: " << usb.problems.front() << '\n';
    }
    printTerminalQr(data, std::cerr);
    std::cerr << pairingNotice(code, data) << "; waiting for phone...\n";
    std::cerr.flush();
}

CommandOutcome runPairAsync(
    const DaemonConnection& daemon, const ParsedArgs& args, json params, const std::string& waitCmd
) {
    auto outcome = needsPairing(daemon, "nlk devices", std::move(params), waitCmd);
    if (!outcome.failure || outcome.failure->code != ErrorCode::needs_user_action) {
        return outcome;
    }
    const auto code          = outcome.details.data.value("code", std::string());
    outcome.failure->message = pairingNotice(code, outcome.details.data);
    outcome.details.then     = "nlk wait device --timeout 300";
    if (!args.has("usb")) {
        return outcome;
    }
    const auto usb = inspectUsbPairing(outcome.details.data);
    if (usb.adbMissing) {
        return adbMissingOutcome(usb, code, outcome.details.data, false, waitCmd);
    }
    applyNonWaitUsbDetails(outcome, usb, code);
    return outcome;
}

CommandOutcome finishWaitPairOutcome(
    const DaemonConnection& daemon, const host::ControlResponse& paired, const json& opened, const std::string& waitCmd
) {
    if (!paired.ok) {
        auto       failure   = failed(paired, waitCmd);
        const bool stillOpen = !daemon.ephemeral && paired.failure.error.code == ErrorCode::timeout
                            && paired.failure.then == "nlk wait device --timeout 300";
        if (daemon.ephemeral) {
            failure.details.then = waitCmd;
        }
        if (failure.details.data.is_null()) {
            failure.details.data = stillOpen ? opened : sanitizeClosedPairingData(opened);
        }
        return failure;
    }
    CommandOutcome success;
    success.data         = paired.result;
    success.data["code"] = opened.value("code", std::string());
    return success;
}

CommandOutcome runPairWait(const DaemonConnection& daemon, const WaitPairOptions& options, json params) {
    const auto opened = callDaemon(daemon, "pair.open", std::move(params), 60s);
    if (!opened.ok) {
        stopEphemeralDaemon(daemon);
        return failed(opened);
    }
    const auto code = opened.result.value("code", std::string());
    const auto usb  = options.args.has("usb") ? inspectUsbPairing(opened.result) : UsbPairReport{};
    if (usb.adbMissing) {
        stopEphemeralDaemon(daemon);
        return adbMissingOutcome(usb, code, opened.result, true, options.waitCmd);
    }
#ifndef _WIN32
    if (options.context.json && usb.sent.empty()) {
        (void)callDaemon(daemon, "pair.cancel", json::object(), 5s);
        CommandOutcome outcome;
        outcome.failure = makeError(
            ErrorCode::needs_user_action,
            "Could not send the pairing request over USB"
                + (usb.problems.empty() ? std::string() : " (" + usb.problems.front() + ")")
                + ", and no desktop pairing window is available in --wait --json mode on this platform"
        );
        outcome.details.then = "nlk pair --json";
        outcome.details.data = sanitizeClosedPairingData(opened.result);
        return outcome;
    }
#endif
    emitWaitPairPrompt(options.context, usb, code, opened.result);
    json waitParams{{"timeout_ms", options.timeout.count()}};
    if (opened.result.contains("pairing_id")) {
        waitParams["pairing_id"] = opened.result.at("pairing_id");
    }
    const auto paired = callDaemon(daemon, "pair.wait", waitParams, options.timeout + kSlack);
    if (daemon.ephemeral) {
        if (!paired.ok) {
            (void)callDaemon(daemon, "pair.cancel", json::object(), 5s);
        }
        stopEphemeralDaemon(daemon);
    }
    return finishWaitPairOutcome(daemon, paired, opened.result, options.waitCmd);
}

Result<CommandOutcome> runPair(const ParsedArgs& args, Context& context) {
    if (args.has("serial") && !args.has("usb")) {
        return makeError(ErrorCode::invalid_argument, "--serial only applies with --usb");
    }
    if (args.has("timeout") && !args.has("wait")) {
        return makeError(ErrorCode::invalid_argument, "--timeout only applies with --wait");
    }
#ifndef _WIN32
    if (args.has("wait") && context.json && !args.has("usb")) {
        return makeError(
            ErrorCode::invalid_argument,
            "nlk pair --wait --json requires a desktop pairing window or --usb on this platform",
            "Run `nlk pair --json` followed by `nlk wait device --timeout 300`, or omit `--json` to display the terminal QR code"
        );
    }
#endif
    auto timeout = timeoutArg(args, 300);
    if (!timeout) {
        return std::move(timeout).error();
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const bool waitMode = args.has("wait");
    auto       params   = buildPairParams(args, context, waitMode);
    const auto waitCmd  = waitPairCommand(&args);
    if (waitMode) {
        return runPairWait(daemon.value(), {args, context, timeout.value(), waitCmd}, std::move(params));
    }
    return runPairAsync(daemon.value(), args, std::move(params), waitCmd);
}

void humanPair(const json& data, std::ostream& out) {
    const auto device = data.value("device", json::object());
    out << "paired " << device.value("name", "phone") << " (" << device.value("id", "") << ")\n";
}

std::optional<std::filesystem::path> findAdbFor(const Context& context) {
    return host::adb::findAdb([&context](std::string_view name) -> std::optional<std::string> {
        return context.environment != nullptr && context.environment->get ? context.environment->get(name) : std::nullopt;
    });
}

std::string pathUtf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

Result<CommandOutcome> runUsb(const ParsedArgs& args, Context& context) {
    const auto action = args.positionals.empty() ? std::string("status") : args.positionals.front();
    auto       daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    json params{{"enabled", action == "on"}};
    if (action == "on") {
        if (const auto adb = findAdbFor(context)) {
            params["adb"] = pathUtf8(*adb); // daemon 看不到用户刚改的 PATH，用 nlk 当前的环境找
        }
    }
    const auto response = action == "status"
                            ? callDaemon(daemon.value(), "usb.status", json::object(), 10s)
                            : callDaemon(daemon.value(), "usb.set", params, 30s);
    if (!response.ok) {
        return failed(response, "nlk usb " + action);
    }
    CommandOutcome outcome;
    outcome.data = response.result;
    return outcome;
}

void humanUsb(const json& data, std::ostream& out) {
    out << "usb route  " << (data.value("enabled", false) ? "on" : "off");
    if (!data.value("adb", json()).is_null()) {
        out << "  (adb " << data.at("adb").get<std::string>() << ")";
    }
    out << '\n';
    for (const auto& device : data.value("devices", json::array())) {
        out << "  " << device.value("serial", "") << "  " << device.value("state", "")
            << (device.value("reverse", false) ? "  reverse ok" : "  no reverse");
        if (device.contains("error")) {
            out << "  " << device.at("error").get<std::string>();
        }
        out << '\n';
    }
    if (!data.value("last_error", json()).is_null()) {
        out << "last error " << data.at("last_error").get<std::string>() << '\n';
    }
    if (data.value("enabled", false) && data.value("devices", json::array()).empty()) {
        out << "no phone on USB (adb devices is empty)\n";
    }
}

// ---- launch / stop / wait / status -------------------------------------------

constexpr const char* kDefaultWorld = "netherlink_test";

// {游戏是否在运行, 所在存档}
std::pair<bool, std::string> currentWorld(const host::ControlResponse& state) {
    if (!state.ok) {
        return {false, {}};
    }
    const auto game  = state.result.value("state", json::object()).value("game", json::object());
    const auto phase = game.value("phase", "none");
    const bool live  = phase != "none" && phase != "exited";
    return {live, live ? game.value("world_id", "") : std::string()};
}

struct SyncRequest {
    std::vector<std::filesystem::path> dirs;
    std::optional<std::string>         world;   // 没给时：游戏正在运行的存档，否则默认存档
    std::string                        mode = "auto";
    std::string                        codec = "zstd";
    bool                               dryRun = false;
    milliseconds                       timeout{90'000};
    std::string                        rerun;   // 失败时 then 里的命令
    const host::McdevProject*          project = nullptr; // 工程：同步前先下发存档设置
};

Result<std::optional<host::McdevProject>> projectFor(const ParsedArgs& args, bool implicit);
Result<CommandOutcome>                    syncToDevice(Context& context, const std::string& device, const SyncRequest& request);

Result<CommandOutcome> runLaunch(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 90);
    if (!timeout) {
        return std::move(timeout).error();
    }
    if (args.has("fresh") && args.has("reuse")) {
        return makeError(ErrorCode::invalid_argument, "--fresh and --reuse cannot be combined");
    }
    // 工程模式（与 mcdk run 相同）：没给 --world 时读当前目录的 .mcdev.json，按它的存档启动，启动前先同步 Mod
    auto project = projectFor(args, !args.has("world"));
    if (!project) {
        return std::move(project).error();
    }
    std::optional<std::string> world = args.value("world");
    bool                       fresh = args.has("fresh");
    if (project.value()) {
        if (!world) {
            world = project.value()->worldId;
        }
        fresh = fresh || project.value()->resetWorld;
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto device   = deviceArg(args);
    const auto deadline = std::chrono::steady_clock::now() + timeout.value();
    const auto remaining = [deadline] {
        return std::max(milliseconds(1000), std::chrono::duration_cast<milliseconds>(deadline - std::chrono::steady_clock::now()));
    };

    const auto online = waitDevice(daemon.value(), device, std::min(remaining(), milliseconds(15'000)));
    if (wantsPairing(online)) {
        return needsPairing(daemon.value(), commandLine("launch", args));
    }
    if (!online.ok) {
        return failed(online, commandLine("launch", args));
    }

    // reset_world 与 --reuse：游戏已经在这个存档里时直接复用（与 mcdk run --reuse 相同），否则重建
    if (fresh && !args.has("fresh") && args.has("reuse")) {
        const auto state = callDaemon(daemon.value(), "device.state", {{"device", device}}, 10s);
        if (const auto game = currentWorld(state); game.first && game.second == world.value_or(kDefaultWorld)) {
            fresh = false;
        }
    }
    json syncData = nullptr;
    int  syncExit = 0;
    if (project.value() && !args.has("no-sync")) {
        SyncRequest request;
        request.dirs    = project.value()->modDirs;
        request.world   = world;
        request.mode    = fresh ? "none" : "auto"; // 要重建存档时不必先重载
        request.timeout = timeout.value();
        request.rerun   = commandLine("launch", args);
        request.project = &*project.value();
        auto synced     = syncToDevice(context, device, request);
        if (!synced) {
            return std::move(synced).error();
        }
        if (synced.value().failure) {
            return std::move(synced).value();
        }
        syncData = std::move(synced.value().data);
        syncExit = synced.value().exitCode; // 有模块热更失败（6）时照常启动，退出码保留
    }

    if (fresh) {
        // 重建存档：游戏正在用这个存档时先结束游戏，再删除存档数据，进入时按存档配置重新创建
        const auto target = world.value_or(kDefaultWorld);
        const auto state  = callDaemon(daemon.value(), "device.state", {{"device", device}}, 10s);
        if (const auto game = currentWorld(state); game.first && game.second == target) {
            const auto stopped = deviceCall(daemon.value(), device, "game.stop", json::object(), 15s);
            if (!stopped.ok) {
                return failed(stopped);
            }
            const auto exited = callDaemon(daemon.value(), "device.wait",
                                           {{"device", device}, {"state", "exited"}, {"session", stopped.result.value("session", "")},
                                            {"timeout_ms", 30'000}},
                                           30s + kSlack);
            if (!exited.ok) {
                return failed(exited);
            }
        }
        const auto reset = deviceCall(daemon.value(), device, "world.reset", {{"id", target}}, 30s);
        if (!reset.ok && !(reset.failure.error.code == ErrorCode::invalid_argument && reset.failure.error.message.starts_with("No world named"))) {
            return failed(reset);
        }
    }

    json params{{"reuse", args.has("reuse") && !fresh}};
    if (world) {
        params["world"]      = *world;
        params["world_name"] = project.value() ? project.value()->worldSettings.value("name", *world) : *world;
    }
    const auto launched = deviceCall(daemon.value(), device, "game.launch", params, 30s);
    if (!launched.ok) {
        return failed(launched);
    }
    const auto waitFor = args.value("wait").value_or("world");
    const auto session = launched.result.value("session", "");
    CommandOutcome outcome;
    outcome.data = {{"launch", launched.result}};
    if (waitFor == "none") {
        return outcome;
    }
    const auto reached = callDaemon(daemon.value(), "device.wait",
                                    {{"device", device}, {"state", waitFor}, {"session", session}, {"timeout_ms", remaining().count()}},
                                    remaining() + kSlack);
    if (!reached.ok) {
        auto failure = failed(reached, "nlk wait " + waitFor + " --session " + session + " --timeout 90");
        if (failure.details.data.is_object()) {
            failure.details.data = {{"launch", launched.result}, {"current", summarize(failure.details.data)}};
        }
        return failure;
    }
    outcome.data            = summarize(reached.result);
    outcome.data["reused"]  = launched.result.value("reused", false);
    if (project.value()) {
        outcome.data["project"] = project.value()->toJson();
        outcome.data["fresh"]   = fresh;
    }
    if (!syncData.is_null()) {
        syncData.erase("project");
        outcome.data["sync"] = std::move(syncData);
    }
    outcome.exitCode = syncExit;
    return outcome;
}

Result<CommandOutcome> runStop(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 30);
    if (!timeout) {
        return std::move(timeout).error();
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto device  = deviceArg(args);
    const auto stopped = deviceCall(daemon.value(), device, "game.stop", json::object(), 15s);
    if (!stopped.ok) {
        return failed(stopped);
    }
    CommandOutcome outcome;
    if (!stopped.result.value("stopped", false)) {
        outcome.data = {{"stopped", false}, {"note", "The game was not running"}};
        return outcome;
    }
    const auto session = stopped.result.value("session", "");
    const auto exited  = callDaemon(daemon.value(), "device.wait",
                                    {{"device", device}, {"state", "exited"}, {"session", session}, {"timeout_ms", timeout.value().count()}},
                                    timeout.value() + kSlack);
    if (!exited.ok) {
        return failed(exited, "nlk wait exited --session " + session);
    }
    outcome.data            = summarize(exited.result);
    outcome.data["stopped"] = true;
    return outcome;
}

Result<CommandOutcome> runWait(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 90);
    if (!timeout) {
        return std::move(timeout).error();
    }
    auto after = integerArg(args, "after", -1);
    if (!after) {
        return std::move(after).error();
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto state = args.positionals.front();
    json params{{"device", deviceArg(args)}, {"state", state}, {"timeout_ms", timeout.value().count()}};
    if (const auto session = args.value("session")) {
        params["session"] = *session;
    }
    if (after.value() >= 0) {
        params["after_epoch"] = after.value();
    }
    const auto reached = callDaemon(daemon.value(), "device.wait", params, timeout.value() + kSlack);
    if (!reached.ok) {
        if (state != "device" && wantsPairing(reached)) {
            return needsPairing(daemon.value(), commandLine("wait", args));
        }
        auto failure = failed(reached, commandLine("wait", args));
        if (failure.details.data.is_object() && failure.details.data.contains("state")) {
            failure.details.data = summarize(failure.details.data);
        }
        return failure;
    }
    CommandOutcome outcome;
    outcome.data = summarize(reached.result);
    return outcome;
}

Result<CommandOutcome> runStatus(const ParsedArgs& args, Context& context) {
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto response = callDaemon(daemon.value(), "device.state", {{"device", deviceArg(args)}}, 10s);
    if (!response.ok) {
        if (wantsPairing(response)) {
            return needsPairing(daemon.value(), "nlk status");
        }
        return failed(response);
    }
    const auto state  = response.result.value("state", json::object());
    const auto game   = state.value("game", json::object());
    auto       events = game.value("events", json::array());
    if (events.size() > 30) {
        events.erase(events.begin(), events.end() - 30);
    }
    CommandOutcome outcome;
    outcome.data              = summarize(response.result);
    outcome.data["device"]    = response.result.value("device", json::object());
    outcome.data["pid"]       = game.value("pid", 0);
    outcome.data["stage"]     = game.value("stage", json(nullptr));
    outcome.data["timeline"]  = std::move(events);
    outcome.data["runtime"]   = state.value("runtime", json(nullptr));
    outcome.data["readiness"] = state.value("readiness", json(nullptr));
    outcome.data["state_at"]  = response.result.value("state_at", std::int64_t{0}); // unix milliseconds
    return outcome;
}

void humanStatus(const json& data, std::ostream& out) {
    const auto device = data.value("device", json::object());
    const auto route  = device.value("link", json::object()).value("route", json());
    out << "device   " << device.value("name", "?")
        << (device.value("online", false) ? (route == "usb" ? " (online, usb)" : " (online)") : " (offline)") << '\n';
    out << "phase    " << data.value("phase", "none") << '\n';
    if (!data.value("session", json()).is_null()) {
        out << "session  " << data.value("session", "") << "  world " << data.value("world_id", json("")).dump()
            << "  epoch " << data.value("world_epoch", 0) << '\n';
    }
    if (data.contains("exit")) {
        out << "exit     " << data.at("exit").dump() << '\n';
    }
    for (const auto& event : data.value("timeline", json::array())) {
        out << "  " << event.value("stage", "") << '\n';
    }
}

// ---- reload ----------------------------------------------------------------

// 在手机上执行一次重载（reload 与 sync 共用）。python：热更模块，有失败时退出码 6；
// addons / world：记下当前的 world_epoch，重开存档后等它变大，确认已经重新进入世界。
CommandOutcome reloadOnDevice(
    const DaemonConnection& daemon, const std::string& device, const std::string& kind, const json& modules, const milliseconds timeout
) {
    if (kind == "python") {
        const auto response = deviceCall(daemon, device, "game.reload",
                                         {{"kind", "python"}, {"modules", modules}, {"timeout_ms", timeout.count()}}, timeout + 5s);
        if (!response.ok) {
            auto failure = failed(response);
            if (failure.failure->code == ErrorCode::game_not_running) {
                failure.details.then = "nlk launch --reuse";
            }
            return failure;
        }
        CommandOutcome outcome;
        outcome.data = response.result;
        // 有模块热更失败（多半是改出了语法错误或导入错误）：与执行的代码抛异常同样处理
        if (!response.result.value("failed", json::array()).empty()) {
            outcome.exitCode = 6;
        }
        return outcome;
    }

    const auto before = callDaemon(daemon, "device.state", {{"device", device}}, 10s);
    if (!before.ok) {
        return failed(before);
    }
    const auto game    = before.result.value("state", json::object()).value("game", json::object());
    const auto session = game.value("session", "");
    const auto epoch   = game.value("world_epoch", std::int64_t{0});
    if (game.value("phase", "none") != "in_world") {
        CommandOutcome outcome;
        outcome.failure      = makeError(ErrorCode::game_world_not_ready, "The game is not in a world (phase " + game.value("phase", std::string("none")) + ")");
        outcome.details.then = "nlk launch --reuse";
        outcome.details.data = summarize(before.result);
        return outcome;
    }
    const auto started = deviceCall(daemon, device, "game.reload", {{"kind", kind}, {"timeout_ms", 10'000}}, 15s);
    if (!started.ok) {
        return failed(started);
    }
    const auto reached = callDaemon(daemon, "device.wait",
                                    {{"device", device}, {"state", "world"}, {"session", session}, {"after_epoch", epoch},
                                     {"timeout_ms", timeout.count()}},
                                    timeout + kSlack);
    if (!reached.ok) {
        auto failure = failed(reached, "nlk wait world --session " + session + " --after " + std::to_string(epoch) + " --timeout 90");
        if (failure.details.data.is_object() && failure.details.data.contains("state")) {
            failure.details.data = summarize(failure.details.data);
        }
        return failure;
    }
    CommandOutcome outcome;
    outcome.data                   = summarize(reached.result);
    outcome.data["kind"]           = kind;
    outcome.data["previous_epoch"] = epoch;
    return outcome;
}

Result<CommandOutcome> runReload(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 90);
    if (!timeout) {
        return std::move(timeout).error();
    }
    const auto kind = args.positionals.front();
    json modules = json::array();
    if (const auto found = args.options.find("module"); found != args.options.end()) {
        if (kind != "python") {
            return makeError(ErrorCode::invalid_argument, "--module only applies to `nlk reload python`");
        }
        for (const auto& name : found->second) {
            modules.push_back(name);
        }
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    return reloadOnDevice(daemon.value(), deviceArg(args), kind, modules, timeout.value());
}

// ---- shot --------------------------------------------------------------------

// 默认长边：1080p 横屏截出 960x432，够看清界面，又不会占太多上下文
constexpr std::int64_t kDefaultShotEdge = 960;

// 默认输出：<当前目录>/.netherlink/shots/shot-<本地时间>.<格式>
std::filesystem::path defaultShotPath(const std::string& format) {
    const auto now  = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm    local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char name[64];
    std::strftime(name, sizeof(name), "shot-%Y%m%d-%H%M%S", &local);
    // Several actions can capture evidence within one second, including from parallel CLI processes.
    return std::filesystem::current_path() / ".netherlink" / "shots" / (std::string(name) + "-" + host::randomHex(4) + "." + format);
}

Result<CommandOutcome> runShot(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 30);
    if (!timeout) {
        return std::move(timeout).error();
    }
    const auto format = args.value("format").value_or("png");
    // 输出尺寸：--scale 与 --max-edge 二选一；都没给时长边限制为 kDefaultShotEdge（AI 看图时省上下文）
    json size = json::object();
    if (args.has("scale") && args.has("max-edge")) {
        return makeError(ErrorCode::invalid_argument, "Give either --scale or --max-edge, not both");
    }
    if (const auto text = args.value("scale")) {
        double     scale       = 0;
        if (!parseNumber(*text, scale) || !(scale > 0 && scale <= 1)) {
            return makeError(ErrorCode::invalid_argument, "--scale must be a number in (0, 1]");
        }
        size["scale"] = scale;
    } else {
        auto edge = integerArg(args, "max-edge", kDefaultShotEdge);
        if (!edge || edge.value() < 16 || edge.value() > 8192) {
            return makeError(ErrorCode::invalid_argument, "--max-edge must be a number of pixels between 16 and 8192");
        }
        size["max_edge"] = edge.value();
    }
    // 区域：左,上,宽,高，占整个画面的比例
    json region = nullptr;
    if (const auto text = args.value("region")) {
        std::vector<double> values;
        std::size_t         start = 0;
        while (start <= text->size()) {
            const auto end   = std::min(text->find(',', start), text->size());
            double     value = 0;
            if (!parseNumber(std::string_view(*text).substr(start, end - start), value)) {
                values.clear();
                break;
            }
            values.push_back(value);
            start = end + 1;
        }
        if (values.size() != 4 || values[0] < 0 || values[1] < 0 || values[2] <= 0 || values[3] <= 0
            || values[0] + values[2] > 1.0001 || values[1] + values[3] > 1.0001) {
            return makeError(ErrorCode::invalid_argument,
                             "--region must be left,top,width,height as fractions of the screen (0-1), inside the screen",
                             "For example --region 0,0,1,0.15 for the top strip, --region 0.25,0.25,0.5,0.5 for the center");
        }
        region = values;
    }
    auto quality = integerArg(args, "quality", 85);
    if (!quality || quality.value() < 1 || quality.value() > 100) {
        return makeError(ErrorCode::invalid_argument, "--quality must be between 1 and 100");
    }
    std::error_code ignored;
    auto out = args.value("output") ? std::filesystem::absolute(pathFromUtf8(*args.value("output")), ignored) : defaultShotPath(format);

    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto device   = deviceArg(args);
    json request = size;
    request["format"]  = format;
    request["quality"] = quality.value();
    if (!region.is_null()) {
        request["region"] = region;
    }
    const auto captured = deviceCall(daemon.value(), device, "game.shot", request, timeout.value());
    if (!captured.ok) {
        if (wantsPairing(captured)) {
            return needsPairing(daemon.value(), commandLine("shot", args));
        }
        auto failure = failed(captured);
        if (failure.failure->code == ErrorCode::game_not_running) {
            failure.details.then = "nlk launch --reuse";
        }
        return failure;
    }
    const auto fetched = callDaemon(daemon.value(), "device.fetch",
                                    {{"device", device}, {"name", captured.result.value("name", "")}, {"out", pathToUtf8(out)},
                                     {"timeout_ms", timeout.value().count()}},
                                    timeout.value() + kSlack);
    if (!fetched.ok) {
        return failed(fetched, commandLine("shot", args));
    }
    CommandOutcome outcome;
    outcome.data = {{"path", fetched.result.value("path", "")},
                    {"width", captured.result.value("width", 0)},
                    {"height", captured.result.value("height", 0)},
                    {"format", format},
                    {"bytes", fetched.result.value("bytes", 0)},
                    {"full_width", captured.result.value("full_width", 0)},
                    {"full_height", captured.result.value("full_height", 0)},
                    {"region", region.is_null() ? json::array({0, 0, 1, 1}) : region},
                    {"region_px", captured.result.value("region_px", json::object())}};
    return outcome;
}

Result<CommandOutcome> runAutomation(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 10);
    if (!timeout || timeout.value().count() < 1 || timeout.value() > 60s) {
        return makeError(ErrorCode::invalid_argument, "--timeout must be between 0.001 and 60 seconds");
    }
    auto params = automationParams(args);
    if (!params) {
        return std::move(params).error();
    }
    params.value()["timeout_ms"] = timeout.value().count();
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto response = deviceCall(daemon.value(), deviceArg(args), "game.automation", std::move(params).value(),
                                     timeout.value() + 5s);
    if (!response.ok) {
        auto failure = failed(response);
        if (failure.failure->code == ErrorCode::not_implemented) {
            failure.failure->hint = "Install the automation-enabled NetherLink APK and restart the test game";
        }
        return failure;
    }
    CommandOutcome outcome;
    outcome.data = response.result;
    if (const auto error = outcome.data.find("error"); error != outcome.data.end() && error->is_object()) {
        const auto code = errorCodeFromString(error->value("code", "")).value_or(ErrorCode::internal_error);
        const auto prefix = outcome.data.contains("index") ? "Step " + std::to_string(outcome.data.value("index", 0) + 1) + ": " : "";
        outcome.failure = makeError(code, prefix + error->value("message", "Game action failed"));
    }
    if (args.has("shot")) {
        // A failed screenshot must not turn a successful input into a retryable command.
        ParsedArgs capture;
        capture.command = "shot";
        if (args.has("device")) {
            capture.options["device"] = {*args.value("device")};
        }
        auto image = runShot(capture, context);
        if (image && !image.value().failure) {
            outcome.data["shot"] = std::move(image.value().data);
        } else {
            outcome.data["shot_error"] = image ? image.value().failure->message : image.error().message;
        }
    }
    return outcome;
}

void humanShot(const json& data, std::ostream& out) {
    const auto px = data.value("region_px", json::object());
    out << data.value("path", "") << "  (" << data.value("width", 0) << "x" << data.value("height", 0) << ", "
        << data.value("bytes", 0) << " bytes; from " << px.value("width", 0) << "x" << px.value("height", 0) << " at "
        << px.value("x", 0) << "," << px.value("y", 0) << " of the " << data.value("full_width", 0) << "x"
        << data.value("full_height", 0) << " screen)\n";
}

// ---- test --------------------------------------------------------------------

constexpr const char* kTestMarker      = "[NL_TEST]";
constexpr const char* kTestDonePattern = R"(\[NL_TEST\].*"done"\s*:\s*true)";

struct TestRun {
    json   cases     = json::array();
    json   malformed = json::array();
    bool   done      = false;
    json   exception = nullptr;
    std::int64_t ms  = 0;

    void parse(const std::string& text, const std::optional<std::regex>& until) {
        if (until && std::regex_search(text, *until)) {
            done = true;
        }
        const auto at = text.find(kTestMarker);
        if (at == std::string::npos) {
            return;
        }
        auto body  = text.substr(at + std::string_view(kTestMarker).size());
        auto value = json::parse(body, nullptr, false);
        if (!value.is_object()) {
            malformed.push_back(text);
            return;
        }
        if (value.value("done", false)) {
            done = true;
            return;
        }
        if (!value.contains("case")) {
            malformed.push_back(text);
            return;
        }
        if (!value.contains("ok") || !value["ok"].is_boolean()) {
            value["ok"] = false; // 没写 ok 的结果按失败算，免得漏报
        }
        cases.push_back(std::move(value));
    }

    [[nodiscard]] std::size_t failedCount() const {
        return static_cast<std::size_t>(std::count_if(cases.begin(), cases.end(), [](const json& item) { return !item.value("ok", false); }));
    }

    [[nodiscard]] json toJson() const {
        json value{{"cases", cases}, {"passed", cases.size() - failedCount()}, {"failed", failedCount()}, {"done", done}, {"ms", ms}};
        if (!exception.is_null()) {
            value["exception"] = exception;
        }
        if (!malformed.empty()) {
            value["malformed"] = malformed;
        }
        return value;
    }
};

Result<std::string> readTestCode(const ParsedArgs& args) {
    if (const auto code = args.value("code")) {
        if (!args.positionals.empty()) {
            return makeError(ErrorCode::invalid_argument, "Give either a test file or -c <code>, not both");
        }
        return *code;
    }
    if (args.positionals.empty()) {
        return makeError(ErrorCode::invalid_argument, "Give a test file, '-' for stdin, or -c <code>");
    }
    if (args.positionals.front() == "-") {
        return std::string(std::istreambuf_iterator<char>(std::cin), {});
    }
    std::ifstream in(pathFromUtf8(args.positionals.front()), std::ios::binary);
    if (!in) {
        return makeError(ErrorCode::invalid_argument, "Cannot read " + args.positionals.front());
    }
    return std::string(std::istreambuf_iterator<char>(in), {});
}

Result<CommandOutcome> runTest(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 60);
    if (!timeout) {
        return std::move(timeout).error();
    }
    auto repeat = integerArg(args, "repeat", 1);
    if (!repeat || repeat.value() < 1 || repeat.value() > 1000) {
        return makeError(ErrorCode::invalid_argument, "--repeat must be between 1 and 1000");
    }
    std::optional<std::regex> until;
    if (const auto pattern = args.value("until")) {
        try {
            until = std::regex(*pattern, std::regex::ECMAScript);
        } catch (const std::regex_error& error) {
            return makeError(ErrorCode::invalid_argument, std::string("--until is not a valid regular expression: ") + error.what());
        }
    }
    auto code = readTestCode(args);
    if (!code) {
        return std::move(code).error();
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto device = deviceArg(args);
    const auto side   = args.value("side").value_or("server");

    json runs     = json::array();
    bool timedOut = false;
    bool failedAny = false;
    for (std::int64_t index = 0; index < repeat.value(); ++index) {
        TestRun    run;
        const auto started  = std::chrono::steady_clock::now();
        const auto deadline = started + timeout.value();
        const auto left     = [&] { return std::max(milliseconds(1000), std::chrono::duration_cast<milliseconds>(deadline - std::chrono::steady_clock::now())); };

        // 先记下日志游标：异步的测试（定时器、事件回调里）把结果打到日志里，只看这之后的行
        const auto tail = deviceCall(daemon.value(), device, "logs", {{"tail", 0}, {"limit", 1}}, 10s);
        if (!tail.ok) {
            if (wantsPairing(tail)) {
                return needsPairing(daemon.value(), commandLine("test", args));
            }
            return failed(tail);
        }
        const auto cursor = tail.result.value("last_seq", std::uint64_t{0});

        const auto executed = deviceCall(daemon.value(), device, "game.exec",
                                         {{"side", side}, {"code", code.value()}, {"timeout_ms", left().count()}}, left() + 5s);
        if (!executed.ok) {
            auto failure = failed(executed);
            if (failure.failure->code == ErrorCode::game_not_running) {
                failure.details.then = "nlk launch --reuse";
            }
            return failure;
        }
        // 同步的测试直接 print 到执行结果的 stdout
        std::istringstream stdoutLines(executed.result.value("stdout", ""));
        // A current app also writes what was printed to the game log; those result lines must not count twice.
        std::multiset<std::string> printed;
        const auto                 result = [](std::string line) {
            const auto at = line.find(kTestMarker);
            line.erase(0, at == std::string::npos ? line.size() : at);
            line.erase(line.find_last_not_of(" \r\n\t") + 1);
            return line;
        };
        for (std::string line; std::getline(stdoutLines, line);) {
            run.parse(line, until);
            if (executed.result.value("echoed", false) && line.find(kTestMarker) != std::string::npos) {
                printed.insert(result(line));
            }
        }
        run.exception = executed.result.value("exception", json());

        if (!run.done && run.exception.is_null()) {
            const auto waited = callDaemon(daemon.value(), "logs.wait",
                                           {{"device", device}, {"after", cursor}, {"regex", until ? *args.value("until") : std::string(kTestDonePattern)},
                                            {"timeout_ms", left().count()}},
                                           left() + kSlack);
            std::uint64_t end = cursor;
            if (waited.ok) {
                end = waited.result.value("line", json::object()).value("seq", cursor);
            } else if (waited.failure.error.code == ErrorCode::timeout) {
                end = waited.failure.data.is_object() ? waited.failure.data.value("next", cursor) : cursor;
            } else {
                return failed(waited);
            }
            // 取回游标之后、结束行为止的全部日志，从中解析结果
            for (std::uint64_t position = cursor; position < end;) {
                const auto page = deviceCall(daemon.value(), device, "logs", {{"after", position}, {"limit", 2000}}, 10s);
                if (!page.ok) {
                    return failed(page);
                }
                const auto lines = page.result.value("lines", json::array());
                for (const auto& line : lines) {
                    if (line.value("seq", std::uint64_t{0}) > end) {
                        continue;
                    }
                    const auto text = line.value("text", "");
                    if (const auto echo = printed.find(result(text)); echo != printed.end()) {
                        printed.erase(echo);
                        continue;
                    }
                    run.parse(text, until);
                }
                const auto next = page.result.value("next", position);
                if (lines.empty() || next <= position) {
                    break;
                }
                position = next;
            }
        }
        run.ms = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - started).count();
        timedOut  = timedOut || (!run.done && run.exception.is_null());
        failedAny = failedAny || run.failedCount() > 0 || !run.exception.is_null();
        runs.push_back(run.toJson());
    }

    std::size_t passed = 0;
    std::size_t failedCases = 0;
    std::size_t failedRuns  = 0;
    for (const auto& run : runs) {
        passed += run.value("passed", std::size_t{0});
        failedCases += run.value("failed", std::size_t{0});
        failedRuns += run.value("failed", 0) > 0 || run.contains("exception") || !run.value("done", false) ? 1 : 0;
    }
    json data{{"runs", runs},
              {"summary", {{"runs", runs.size()}, {"failed_runs", failedRuns}, {"passed", passed}, {"failed", failedCases},
                           {"flaky", failedRuns > 0 && failedRuns < runs.size()}}}};
    CommandOutcome outcome;
    if (timedOut) {
        outcome.failure      = makeError(ErrorCode::timeout, "The test did not report completion (a [NL_TEST] line with \"done\": true) in time");
        outcome.failure->retryable = true;
        outcome.failure->hint = "End the test with print('[NL_TEST] {\"done\": true}') or _netherlink.test_done(), or pass --until <regex>";
        outcome.details.data = std::move(data);
        return outcome;
    }
    outcome.data     = std::move(data);
    outcome.exitCode = failedAny ? 6 : 0; // 与 exec 相同：基础设施正常、被测代码失败
    return outcome;
}

void humanTest(const json& data, std::ostream& out) {
    const auto runs = data.value("runs", json::array());
    for (std::size_t index = 0; index < runs.size(); ++index) {
        const auto& run = runs[index];
        if (runs.size() > 1) {
            out << "run " << index + 1 << ":\n";
        }
        for (const auto& item : run.value("cases", json::array())) {
            out << (item.value("ok", false) ? "PASS  " : "FAIL  ") << item.value("case", json("")).dump();
            if (!item.value("ok", false)) {
                json details = item;
                details.erase("case");
                details.erase("ok");
                if (!details.empty()) {
                    out << "  " << details.dump();
                }
            }
            out << '\n';
        }
        if (run.contains("exception")) {
            out << run["exception"].value("traceback", run["exception"].dump()) << '\n';
        }
        for (const auto& line : run.value("malformed", json::array())) {
            out << "unparsed: " << line.get<std::string>() << '\n';
        }
    }
    const auto summary = data.value("summary", json::object());
    out << summary.value("passed", 0) << " passed, " << summary.value("failed", 0) << " failed";
    if (summary.value("runs", 0) > 1) {
        out << " over " << summary.value("runs", 0) << " runs (" << summary.value("failed_runs", 0) << " failed"
            << (summary.value("flaky", false) ? ", flaky" : "") << ")";
    }
    out << '\n';
}

// ---- world ---------------------------------------------------------------

// remove / reset 多个存档：逐个执行，一个失败不影响其他；结果逐项给出。
CommandOutcome changeWorlds(const DaemonConnection& daemon, const std::string& device, const std::string& action,
                            const std::vector<std::string>& ids) {
    json                     results = json::array();
    std::vector<std::string> failedIds;
    std::optional<Error>     first;
    std::string              reasons;
    for (const auto& id : ids) {
        const auto response = deviceCall(daemon, device, "world." + action, {{"id", id}}, 60s);
        if (response.ok) {
            auto item  = response.result;
            item["ok"] = true;
            results.push_back(std::move(item));
            continue;
        }
        const auto& error = response.failure.error;
        results.push_back({{"id", id}, {"ok", false}, {"error", {{"message", error.message}}}});
        failedIds.push_back(id);
        reasons += (reasons.empty() ? "" : "; ") + id + ": " + error.message;
        if (!first) {
            first = error;
        }
    }
    CommandOutcome outcome;
    outcome.data = {{"action", action}, {"results", std::move(results)}};
    if (first) {
        first->message = std::to_string(failedIds.size()) + " of " + std::to_string(ids.size()) + " worlds failed: " + reasons;
        std::string rerun = "nlk world " + action;
        for (const auto& id : failedIds) {
            rerun += " " + id;
        }
        outcome.details.then = first->code == ErrorCode::game_world_not_ready ? "nlk stop && " + rerun : "";
        outcome.details.data = outcome.data;
        outcome.failure      = std::move(first);
    }
    return outcome;
}

Result<CommandOutcome> runWorld(const ParsedArgs& args, Context& context) {
    const auto action = args.positionals.front();
    const auto id     = args.positionals.size() > 1 ? args.positionals[1] : std::string();
    if (action != "list" && id.empty()) {
        return makeError(ErrorCode::invalid_argument, "nlk world " + action + " needs a world id");
    }
    std::vector<std::string> ids;
    for (std::size_t i = 1; i < args.positionals.size(); ++i) {
        if (std::find(ids.begin(), ids.end(), args.positionals[i]) == ids.end()) {
            ids.push_back(args.positionals[i]);
        }
    }
    if ((action == "create" || action == "list") && ids.size() > 1) {
        return makeError(ErrorCode::invalid_argument, "nlk world " + action + " takes at most one world id");
    }
    json params{{"id", id}};
    if (action == "create") {
        for (const auto& [option, key] : {std::pair{"name", "name"}, std::pair{"seed", "seed"}, std::pair{"type", "type"},
                                          std::pair{"mode", "game_mode"}, std::pair{"difficulty", "difficulty"}}) {
            if (const auto value = args.value(option)) {
                params[key] = *value;
            }
        }
        for (const auto& [option, key] : {std::pair{"cheats", "cheats"}, std::pair{"keep-inventory", "keep_inventory"},
                                          std::pair{"daylight-cycle", "daylight_cycle"}, std::pair{"weather-cycle", "weather_cycle"},
                                          std::pair{"mob-spawn", "mob_spawn"}}) {
            if (const auto value = args.value(option)) {
                params[key] = *value == "true";
            }
        }
    } else {
        for (const auto* option : {"name", "seed", "type", "mode", "difficulty", "cheats", "keep-inventory", "daylight-cycle", "weather-cycle", "mob-spawn"}) {
            if (args.has(option)) {
                return makeError(ErrorCode::invalid_argument, "--" + std::string(option) + " only applies to `nlk world create`");
            }
        }
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto device = deviceArg(args);
    const auto online = waitDevice(daemon.value(), device, 15s);
    if (wantsPairing(online)) {
        return needsPairing(daemon.value(), commandLine("world", args));
    }
    if (!online.ok) {
        return failed(online, commandLine("world", args));
    }
    if ((action == "remove" || action == "reset") && ids.size() > 1) {
        return changeWorlds(daemon.value(), device, action, ids);
    }
    const auto response = deviceCall(daemon.value(), device, "world." + action, action == "list" ? json::object() : params, 60s);
    if (!response.ok) {
        auto failure = failed(response);
        if (failure.failure->code == ErrorCode::game_world_not_ready) {
            failure.details.then = "nlk stop && " + commandLine("world", args);
        }
        return failure;
    }
    CommandOutcome outcome;
    outcome.data           = response.result;
    outcome.data["action"] = action;
    return outcome;
}

void humanWorld(const json& data, std::ostream& out) {
    const auto action = data.value("action", "");
    if (action == "list") {
        for (const auto& world : data.value("worlds", json::array())) {
            out << (world.value("in_use", false) ? "* " : "  ") << world.value("id", "") << "  \"" << world.value("name", "") << "\"  "
                << world.value("type", "") << "/" << world.value("game_mode", "") << (world.value("created", false) ? "" : "  (not created yet)")
                << "  packs: " << world.value("behavior_packs", json::array()).size() << " behavior, "
                << world.value("resource_packs", json::array()).size() << " resource";
            // 旧版 APK 不报告大小和时间
            if (const auto bytes = world.value("size_bytes", std::uintmax_t{0}); bytes >= 1024 * 1024) {
                out << "  " << (bytes + 512 * 1024) / (1024 * 1024) << " MB";
            } else if (bytes > 0) {
                out << "  <1 MB";
            }
            if (const auto played = world.value("last_played", std::int64_t{0}); played > 0) {
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
                const auto days = std::max<std::int64_t>(0, (now - played) / (24 * 60 * 60 * 1000));
                out << "  played " << (days == 0 ? std::string("today") : std::to_string(days) + "d ago");
            }
            out << '\n';
        }
        return;
    }
    if (action == "create") {
        const auto world = data.value("world", json::object());
        out << "created world " << world.value("id", "") << " (" << world.value("type", "") << ", " << world.value("game_mode", "")
            << ", seed " << world.value("seed", "") << "); it is generated when you first enter it: nlk launch --world "
            << world.value("id", "") << '\n';
        return;
    }
    if (data.contains("results")) {
        for (const auto& item : data["results"]) {
            out << action << " " << item.value("id", "") << ": " << (item.value("ok", false) ? "done" : "failed") << '\n';
        }
        return;
    }
    out << action << " " << data.value("id", "") << ": removed " << data.value("removed_paths", json::array()).size() << " world folder(s)";
    if (data.contains("removed_packs")) {
        out << ", deleted " << data["removed_packs"].size() << " pack(s) no other world uses";
    }
    out << '\n';
}

// ---- sync --------------------------------------------------------------------

// .mcdev.json（MCDevTool 工程）：--project / --config / --set 显式指定时一定读取；
// implicit 为 true 时还会在当前目录自动发现（没有就当作不是工程）。
Result<std::optional<host::McdevProject>> projectFor(const ParsedArgs& args, const bool implicit) {
    host::McdevProjectOptions options;
    if (const auto project = args.value("project")) {
        options.project = pathFromUtf8(*project);
    }
    if (const auto config = args.value("config")) {
        options.config = pathFromUtf8(*config);
    }
    if (const auto found = args.options.find("set"); found != args.options.end()) {
        options.overrides = found->second;
    }
    if (!implicit && !options.project && !options.config && options.overrides.empty()) {
        return std::optional<host::McdevProject>();
    }
    return host::loadMcdevProject(options);
}

// 同步若干 Mod 目录到手机上的一个存档，再按 mode 重载（nlk sync 与工程模式的 nlk launch 共用）。
Result<CommandOutcome> syncToDevice(Context& context, const std::string& device, const SyncRequest& request) {
    // 本机指纹缓存（所有目录共用一个文件，按绝对路径记录）：大小与修改时间没变的文件不再读取
    const auto cacheFile = homeFor(context) / "cache" / "sync-hashes.txt";
    HashCache  cache;
    cache.load(cacheFile);
    auto packs = host::scanModDirs(request.dirs, &cache);
    if (!packs) {
        return std::move(packs).error();
    }
    (void)cache.save(cacheFile);

    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto state = callDaemon(daemon.value(), "device.state", {{"device", device}}, 10s);
    if (wantsPairing(state)) {
        return needsPairing(daemon.value(), request.rerun);
    }
    const auto game  = currentWorld(state);
    const auto world = request.world.value_or(game.first && !game.second.empty() ? game.second : std::string(kDefaultWorld));

    json data = json::object();
    if (request.project != nullptr && !request.dryRun) {
        auto settings  = request.project->worldSettings;
        settings["id"] = world;
        const auto configured = deviceCall(daemon.value(), device, "world.configure", settings, 30s);
        if (!configured.ok) {
            return failed(configured, request.rerun);
        }
        data["world_created"] = configured.result.value("created", false);
    }

    // 清单按页取：文件多时一次回复放不下（单帧 1 MiB）。旧版 agent 不认识分页参数，第一页就是全部
    const auto  started  = std::chrono::steady_clock::now();
    auto        manifest = host::manifestRequest(packs.value(), world);
    json        remote   = nullptr;
    std::size_t requests = 0;
    for (bool more = true; more;) {
        const auto page = deviceCall(daemon.value(), device, "sync.manifest", manifest, 60s);
        ++requests;
        if (wantsPairing(page)) {
            return needsPairing(daemon.value(), request.rerun);
        }
        if (!page.ok) {
            return failed(page);
        }
        auto merged = host::mergeManifestPage(remote, page.result, manifest);
        if (!merged) {
            return std::move(merged).error();
        }
        more = merged.value();
    }
    const auto plan = host::planSync(packs.value(), remote);
    data.update(host::toJson(plan));
    json dirs = json::array();
    for (const auto& dir : request.dirs) {
        std::error_code ignored;
        dirs.push_back(pathToUtf8(std::filesystem::weakly_canonical(dir, ignored)));
    }
    data["dirs"]  = std::move(dirs);
    data["world"] = world;
    data["cache"] = {{"local_hits", cache.hits()}, {"local_misses", cache.misses()}, {"device", remote.value("cache", json::object())}};
    if (request.project != nullptr) {
        data["project"] = request.project->toJson();
    }
    if (request.dryRun) {
        data["dry_run"] = true;
        CommandOutcome outcome;
        outcome.data = std::move(data);
        return outcome;
    }

    // 上传：daemon 读本地文件，经数据通道一次发完全部变更文件（不走 base64、不逐个等回复）
    json files = json::array();
    for (std::size_t index = 0; index < plan.packs.size(); ++index) {
        const auto& pack = packs.value()[index];
        for (const auto& file : plan.packs[index].upload) {
            files.push_back({{"local", pathToUtf8(joinRelative(pack.dir, file.path))}, {"type", pack.type}, {"name", pack.name},
                             {"path", file.path}, {"size", file.size}, {"hash", file.hash}});
        }
    }
    if (!files.empty()) {
        const auto uploadTimeout = std::max(request.timeout, milliseconds(300'000));
        const auto uploaded      = callDaemon(daemon.value(), "device.upload",
                                              {{"device", device}, {"files", std::move(files)}, {"codec", request.codec},
                                               {"timeout_ms", uploadTimeout.count()}},
                                              uploadTimeout + kSlack);
        ++requests;
        if (!uploaded.ok) {
            return failed(uploaded, request.rerun);
        }
        data["upload"] = uploaded.result;
    }
    for (std::size_t index = 0; index < plan.packs.size(); ++index) {
        const auto& changes = plan.packs[index];
        const auto& pack    = packs.value()[index];
        if (!changes.remove.empty()) {
            const auto removed = deviceCall(daemon.value(), device, "sync.delete",
                                            {{"type", pack.type}, {"name", pack.name}, {"paths", changes.remove}}, 60s);
            ++requests;
            if (!removed.ok) {
                return failed(removed, request.rerun);
            }
        }
    }
    const auto committed = deviceCall(daemon.value(), device, "sync.commit", host::activePacks(packs.value(), world), 60s);
    if (!committed.ok) {
        return failed(committed, request.rerun);
    }
    data["active"]          = committed.result.value("active", json::object());
    data["collected_packs"] = committed.result.value("removed", json::array());
    data["transfer"]        = {{"requests", requests + 1},
                               {"ms", std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - started).count()}};

    // 重载：auto 按变更类型选择；只有游戏正在这个存档里时才重载，否则下次进入这个存档时自然加载
    const auto kind = request.mode == "auto" ? plan.reload : request.mode;
    CommandOutcome outcome;
    if (kind == "none") {
        data["reload"] = {{"kind", "none"}};
        outcome.data   = std::move(data);
        return outcome;
    }
    const auto now   = callDaemon(daemon.value(), "device.state", {{"device", device}}, 10s);
    const auto phase = now.ok ? now.result.value("state", json::object()).value("game", json::object()).value("phase", "none")
                              : std::string("unknown");
    const auto running = currentWorld(now);
    if (phase != "in_world" || running.second != world) {
        data["reload"] = {{"kind", kind}, {"skipped", true},
                          {"reason", phase != "in_world" ? "the game is not in a world (phase " + phase + "); the next nlk launch --world " + world + " loads the synced files"
                                                         : "the game is in world " + running.second + ", not " + world}};
        outcome.data   = std::move(data);
        return outcome;
    }
    auto reloaded = reloadOnDevice(daemon.value(), device, kind, kind == "python" ? json(plan.pythonModules) : json::array(), request.timeout);
    reloaded.data["kind"] = kind;
    if (reloaded.failure) {
        // 文件已经同步完成，只是重载失败：带上同步结果
        data["reload"]        = {{"kind", kind}, {"error", reloaded.details.data}};
        reloaded.details.data = std::move(data);
        return reloaded;
    }
    data["reload"]   = std::move(reloaded.data);
    outcome.data     = std::move(data);
    outcome.exitCode = reloaded.exitCode;
    return outcome;
}

Result<CommandOutcome> runSync(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 90);
    if (!timeout) {
        return std::move(timeout).error();
    }
    // 不给目录时：当前目录有 .mcdev.json 就按工程同步（included_mod_dirs 与 world_folder_name），否则同步当前目录
    auto project = projectFor(args, args.positionals.empty());
    if (!project) {
        return std::move(project).error();
    }
    SyncRequest request;
    request.timeout = timeout.value();
    request.mode    = args.value("reload").value_or("auto");
    request.codec   = args.value("codec").value_or("zstd");
    request.dryRun  = args.has("dry-run");
    request.rerun   = commandLine("sync", args);
    if (!args.positionals.empty()) {
        for (const auto& dir : args.positionals) {
            request.dirs.push_back(pathFromUtf8(dir));
        }
    } else if (project.value()) {
        request.dirs = project.value()->modDirs;
    } else {
        request.dirs.push_back(std::filesystem::path("."));
    }
    if (const auto world = args.value("world")) {
        request.world = *world;
    } else if (project.value()) {
        request.world = project.value()->worldId;
    }
    if (project.value()) {
        request.project = &*project.value();
    }
    return syncToDevice(context, deviceArg(args), request);
}

void humanSync(const json& data, std::ostream& out) {
    if (const auto project = data.find("project"); project != data.end()) {
        out << "project " << project->value("config", "") << " -> world " << data.value("world", "")
            << (data.value("world_created", false) ? " (created)" : "") << '\n';
        for (const auto& key : project->value("unsupported", json::array())) {
            out << "  not supported on the phone: " << key.get<std::string>() << '\n';
        }
        for (const auto& key : project->value("unknown", json::array())) {
            out << "  unknown --set key: " << key.get<std::string>() << '\n';
        }
    }
    for (const auto& pack : data.value("packs", json::array())) {
        out << pack.value("type", "") << " pack " << pack.value("source", "") << " [" << pack.value("name", "") << "]"
            << (pack.value("added", false) ? " (new)" : "") << ": "
            << pack.value("upload", json::array()).size() << " uploaded, " << pack.value("remove", json::array()).size() << " deleted\n";
    }
    for (const auto& pack : data.value("removed_packs", json::array())) {
        out << "disabled " << pack.value("type", "") << " pack " << pack.value("name", "") << " in world " << data.value("world", "") << '\n';
    }
    for (const auto& pack : data.value("collected_packs", json::array())) {
        out << "deleted " << pack.value("type", "") << " pack " << pack.value("name", "") << " (no world uses it)\n";
    }
    if (data.contains("transfer")) {
        out << "world " << data.value("world", "") << ": " << data.value("upload_files", 0) << " files, " << data.value("upload_bytes", 0)
            << " bytes";
        if (data.contains("upload")) {
            out << " (" << data["upload"].value("wire_bytes", 0) << " on the wire, " << data["upload"].value("codec", "") << ")";
        }
        out << " in " << data["transfer"].value("requests", 0) << " requests, " << data["transfer"].value("ms", 0) << " ms\n";
    }
    if (data.value("dry_run", false)) {
        out << "dry run: would reload " << data.value("reload", "none") << '\n';
        return;
    }
    const auto reload = data.value("reload", json::object());
    const auto kind   = reload.value("kind", "none");
    if (kind == "none") {
        out << "no reload needed\n";
    } else if (reload.value("skipped", false)) {
        out << "reload " << kind << " skipped: " << reload.value("reason", "") << '\n';
    } else if (kind == "python") {
        out << "reloaded python: " << reload.value("updated", json::array()).size() << " updated, "
            << reload.value("failed", json::array()).size() << " failed\n";
        for (const auto& item : reload.value("failed", json::array())) {
            out << "FAILED   " << item.value("module", "") << ": " << item.value("message", "") << '\n' << item.value("traceback", "") << '\n';
        }
    } else {
        out << "reloaded " << kind << ", world_epoch " << reload.value("previous_epoch", 0) << " -> " << reload.value("world_epoch", 0) << '\n';
    }
}

void humanReload(const json& data, std::ostream& out) {
    if (data.value("kind", "") != "python") {
        out << "reloaded " << data.value("kind", "") << ", world_epoch " << data.value("previous_epoch", 0) << " -> "
            << data.value("world_epoch", 0) << '\n';
        return;
    }
    for (const auto& item : data.value("updated", json::array())) {
        out << "updated  " << item.value("module", "") << '\n';
    }
    for (const auto& item : data.value("failed", json::array())) {
        out << "FAILED   " << item.value("module", "") << ": " << item.value("message", "") << '\n'
            << item.value("traceback", "") << '\n';
    }
    if (data.value("updated", json::array()).empty() && data.value("failed", json::array()).empty()) {
        out << "no changed modules\n";
    }
}

// ---- exec / logs / call ----------------------------------------------------

Result<std::string> readCode(const ParsedArgs& args) {
    const bool fromStdin = !args.positionals.empty() && args.positionals.front() == "-";
    const int  sources   = (args.has("code") ? 1 : 0) + (args.has("file") ? 1 : 0) + (fromStdin ? 1 : 0);
    if (sources != 1) {
        return makeError(ErrorCode::invalid_argument, "Give the code with exactly one of -c <code>, -f <file> or - (stdin)");
    }
    if (const auto code = args.value("code")) {
        return *code;
    }
    if (const auto file = args.value("file")) {
        std::ifstream in(std::filesystem::path(std::u8string(file->begin(), file->end())), std::ios::binary);
        if (!in) {
            return makeError(ErrorCode::invalid_argument, "Cannot read " + *file);
        }
        return std::string(std::istreambuf_iterator<char>(in), {});
    }
    return std::string(std::istreambuf_iterator<char>(std::cin), {});
}

Result<CommandOutcome> runExec(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 30);
    if (!timeout) {
        return std::move(timeout).error();
    }
    auto code = readCode(args);
    if (!code) {
        return std::move(code).error();
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto response = deviceCall(daemon.value(), deviceArg(args), "game.exec",
                                     {{"side", args.value("side").value_or("client")}, {"code", code.value()},
                                      {"timeout_ms", timeout.value().count()}},
                                     timeout.value() + 5s); // 比游戏内执行的时限多一点，超时由游戏侧报告
    if (!response.ok) {
        if (wantsPairing(response)) {
            return needsPairing(daemon.value(), "nlk exec ...");
        }
        auto failure = failed(response);
        if (failure.failure->code == ErrorCode::game_not_running) {
            failure.details.then = "nlk launch --reuse";
        }
        return failure;
    }
    CommandOutcome outcome;
    outcome.data = response.result;
    // 基础设施成功、用户代码抛了异常：外层 ok=true，退出码 6（design.md §4.5）
    if (!response.result.value("exception", json()).is_null()) {
        outcome.exitCode = 6;
    }
    return outcome;
}

void humanExec(const json& data, std::ostream& out) {
    const auto stdoutText = data.value("stdout", "");
    if (!stdoutText.empty()) {
        out << stdoutText << (stdoutText.back() == '\n' ? "" : "\n");
    }
    if (const auto exception = data.value("exception", json()); !exception.is_null()) {
        out << exception.value("traceback", exception.dump()) << '\n';
    } else if (!data.value("value", json()).is_null()) {
        out << data.value("repr", "") << '\n';
    }
}

// Runs one of the profiling scripts and hands back the value it left.
Result<CommandOutcome> runScript(const ParsedArgs& args, DaemonConnection& daemon, const std::string& side, const std::string& code) {
    const auto response = deviceCall(daemon, deviceArg(args), "game.exec",
                                     {{"side", side}, {"code", code}, {"timeout_ms", 30'000}}, 35s);
    if (!response.ok) {
        if (wantsPairing(response)) {
            return needsPairing(daemon, "nlk " + args.command);
        }
        auto failure = failed(response);
        if (failure.failure->code == ErrorCode::game_not_running) {
            failure.details.then = "nlk launch --reuse";
        }
        return failure;
    }
    if (const auto exception = response.result.value("exception", json()); !exception.is_null()) {
        return makeError(ErrorCode::internal_error, "The script failed in the game: " + exception.value("traceback", ""));
    }
    CommandOutcome outcome;
    outcome.data = response.result.value("value", json());
    return outcome;
}

Result<CommandOutcome> runProfile(const ParsedArgs& args, Context& context) {
    const auto action = args.positionals.empty() ? std::string("run") : args.positionals.front();
    const auto side   = args.value("side").value_or("client");
    const auto order  = args.value("sort").value_or("own");
    auto       seconds = integerArg(args, "seconds", action == "start" ? 60 : 10);
    auto       top     = integerArg(args, "top", 20);
    if (!seconds || seconds.value() < 1 || seconds.value() > 600) {
        return makeError(ErrorCode::invalid_argument, "--seconds must be between 1 and 600");
    }
    if (!top || top.value() < 1 || top.value() > 500) {
        return makeError(ErrorCode::invalid_argument, "--top must be between 1 and 500");
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    // Client and server Python run on different threads, each with a profiler of its own.
    const auto sides = side == "both" ? std::vector<std::string>{"client", "server"} : std::vector<std::string>{side};
    const auto stop  = [&](const std::string& which) {
        return runScript(args, daemon.value(), which,
                         profileStopScript(which, static_cast<int>(top.value()), args.has("all"), order));
    };
    if (action != "stop") {
        // The script's own timer is only the guard for a caller that never comes back.
        const auto guard = static_cast<int>(seconds.value()) + (action == "run" ? 15 : 0);
        for (std::size_t i = 0; i < sides.size(); ++i) {
            auto started = runScript(args, daemon.value(), sides[i], profileStartScript(sides[i], guard));
            if (!started || started.value().failure) {
                for (std::size_t j = 0; j < i; ++j) (void)stop(sides[j]); // do not leave half a sample running
                return started;
            }
            if (action == "start" && i + 1 == sides.size()) {
                if (sides.size() > 1) started.value().data["side"] = side;
                return started;
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(seconds.value()));
    }
    // Stop every side even if one fails, so that no profiler is left running.
    std::vector<std::pair<std::string, json>> results;
    std::optional<Result<CommandOutcome>>     broken;
    for (const auto& which : sides) {
        auto stopped = stop(which);
        if (!stopped || stopped.value().failure) {
            if (!broken) broken.emplace(std::move(stopped));
        } else if (!stopped.value().data.is_null()) results.emplace_back(which, std::move(stopped.value().data));
    }
    if (broken) {
        return std::move(*broken);
    }
    if (results.empty()) {
        return makeError(ErrorCode::invalid_argument,
                         "No profile is running on the " + (side == "both" ? std::string("client or the server") : side)
                             + "; start one with `nlk profile start`");
    }
    CommandOutcome outcome;
    outcome.data = sides.size() > 1 ? mergeProfiles(results, order) : std::move(results.front().second);
    return outcome;
}

Result<CommandOutcome> runFps(const ParsedArgs& args, Context& context) {
    auto seconds = integerArg(args, "seconds", 0);
    if (!seconds || seconds.value() < 0 || seconds.value() > 600) {
        return makeError(ErrorCode::invalid_argument, "--seconds must be between 0 and 600");
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    // One reading now; with --seconds, one more every second.
    json   samples = json::array();
    double sum = 0, lowest = 0;
    for (std::int64_t i = 0;; ++i) {
        auto outcome = runScript(args, daemon.value(), "client", fpsScript());
        if (!outcome || outcome.value().failure) {
            return outcome;
        }
        const auto fps = outcome.value().data.is_number() ? outcome.value().data.get<double>() : 0.0;
        samples.push_back(fps);
        sum    += fps;
        lowest  = i == 0 ? fps : std::min(lowest, fps);
        if (i >= seconds.value()) {
            outcome.value().data = json{{"fps", fps}};
            if (seconds.value() > 0) {
                outcome.value().data["average"] = sum / static_cast<double>(samples.size());
                outcome.value().data["min"]     = lowest;
                outcome.value().data["samples"] = std::move(samples);
            }
            return outcome;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

Result<CommandOutcome> runLogs(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 30);
    if (!timeout) {
        return std::move(timeout).error();
    }
    auto since = integerArg(args, "since", -1);
    auto limit = integerArg(args, "limit", 200);
    if (!since || !limit) {
        return (since ? std::move(limit) : std::move(since)).error();
    }
    if (limit.value() > 2000) {
        return makeError(ErrorCode::invalid_argument, "--limit cannot exceed 2000; use --since with the returned next cursor");
    }
    auto filter = host::LogFilter::compile(args.value("grep").value_or(""), args.value("regex"), args.value("exclude"));
    if (!filter) {
        return std::move(filter).error();
    }
    const auto mode = args.value("mode").value_or("auto");
    pruneLogs(homeFor(context));
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto device = deviceArg(args);

    if (const auto waitFor = args.value("wait-for")) {
        // 从 --since 开始；不给时只看命令开始之后的新行
        std::int64_t after = since.value();
        if (after < 0) {
            const auto head = deviceCall(daemon.value(), device, "logs", {{"tail", 0}, {"limit", 1}}, 10s);
            if (!head.ok) {
                return failed(head);
            }
            after = head.result.value("last_seq", std::int64_t{0});
        }
        json params{{"device", device}, {"after", after}, {"regex", *waitFor}, {"timeout_ms", timeout.value().count()}};
        for (const auto* key : {"grep", "regex", "exclude"}) {
            if (auto value = args.value(key)) {
                params[std::string_view(key) == "regex" ? "include" : key] = *value;
            }
        }
        const auto matched = callDaemon(daemon.value(), "logs.wait", params, timeout.value() + kSlack);
        if (!matched.ok) {
            const auto next = matched.failure.data.is_object() ? matched.failure.data.value("next", after) : after;
            auto retry = args;
            retry.options["since"] = {std::to_string(next)};
            return deliverLogs(failed(matched, commandLine("logs", retry)), daemon.value().home, mode);
        }
        CommandOutcome outcome;
        outcome.data = matched.result;
        return deliverLogs(std::move(outcome), daemon.value().home, mode);
    }

    json params{{"limit", limit.value()}};
    if (since.value() >= 0) {
        params["after"] = since.value();
    } else {
        params["tail"] = limit.value();
    }
    const auto response = deviceCall(daemon.value(), device, "logs", params, 15s);
    if (!response.ok) {
        return failed(response);
    }
    json lines = response.result.value("lines", json::array());
    const auto scanned = lines.size();
    try {
        lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const json& line) {
            return !filter.value().accepts(line.value("text", ""));
        }), lines.end());
    } catch (const std::regex_error& error) {
        return makeError(ErrorCode::invalid_argument, error.what());
    }
    CommandOutcome outcome;
    outcome.data = {{"lines", std::move(lines)}, {"scanned", scanned}, {"next", response.result.value("next", std::uint64_t{0})},
                    {"last_seq", response.result.value("last_seq", std::uint64_t{0})}, {"connected", response.result.value("connected", false)},
                    {"dropped", response.result.value("dropped", std::uint64_t{0})}};
    return deliverLogs(std::move(outcome), daemon.value().home, mode);
}

void humanLogs(const json& data, std::ostream& out) {
    if (data.contains("file")) {
        out << data.at("count") << " records, " << data.at("bytes") << " bytes, next=" << data.at("next")
            << "\n" << data.at("file").get<std::string>() << "\n" << data.at("hint").get<std::string>() << '\n';
        return;
    }
    if (data.contains("matched")) {
        out << data.value("line", json::object()).value("text", "") << '\n';
        return;
    }
    for (const auto& line : data.value("lines", json::array())) {
        out << line.value("text", "") << '\n';
    }
}

Result<CommandOutcome> runCall(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 30);
    if (!timeout) {
        return std::move(timeout).error();
    }
    json params = json::object();
    if (const auto text = args.value("args")) {
        params = json::parse(*text, nullptr, false);
    } else if (const auto file = args.value("args-file")) {
        std::ifstream in(std::filesystem::path(std::u8string(file->begin(), file->end())), std::ios::binary);
        if (!in) {
            return makeError(ErrorCode::invalid_argument, "Cannot read " + *file);
        }
        params = json::parse(std::string(std::istreambuf_iterator<char>(in), {}), nullptr, false);
    }
    if (!params.is_object()) {
        return makeError(ErrorCode::invalid_argument, "--args must be a JSON object");
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto response = deviceCall(daemon.value(), deviceArg(args), args.positionals.front(), std::move(params), timeout.value());
    if (!response.ok) {
        return failed(response);
    }
    CommandOutcome outcome;
    outcome.data = response.result;
    return outcome;
}

} // namespace

SessionHandlers sessionHandlers() {
    SessionHandlers handlers;
    handlers.daemon  = runDaemon;
    handlers.devices = runDevices;
    handlers.pair    = runPair;
    handlers.usb     = runUsb;
    handlers.humanUsb = humanUsb;
    handlers.launch  = runLaunch;
    handlers.stop    = runStop;
    handlers.wait    = runWait;
    handlers.status  = runStatus;
    handlers.exec    = runExec;
    handlers.profile = runProfile;
    handlers.fps     = runFps;
    handlers.humanProfile = humanProfile;
    handlers.humanFps     = humanFps;
    handlers.automation = runAutomation;
    handlers.logs    = runLogs;
    handlers.call    = runCall;
    handlers.reload  = runReload;
    handlers.sync    = runSync;
    handlers.world   = runWorld;
    handlers.shot    = runShot;
    handlers.test    = runTest;
    handlers.humanStatus = humanStatus;
    handlers.humanExec   = humanExec;
    handlers.humanLogs   = humanLogs;
    handlers.humanReload = humanReload;
    handlers.humanSync   = humanSync;
    handlers.humanWorld  = humanWorld;
    handlers.humanShot   = humanShot;
    handlers.humanTest   = humanTest;
    handlers.humanPair   = humanPair;
    return handlers;
}

} // namespace nl::cli
