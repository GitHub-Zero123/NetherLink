// 需要 daemon 的命令（design.md §4.3）：daemon / devices / pair / launch / stop / wait / status / exec / logs / call。
// 每个命令都是一次性的：经本机控制通道问 daemon，阻塞到完成或超时，输出一个 JSON。

#include "session_commands.hpp"

#include "daemon_client.hpp"

#include "netherlink/common/bytes.hpp"
#include "netherlink/common/file_tree.hpp"
#include "netherlink/host/mod_sync.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <sstream>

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
    const auto* begin = text->data();
    const auto [end, error] = std::from_chars(begin, begin + text->size(), seconds);
    if (error != std::errc{} || end != begin + text->size() || seconds <= 0 || seconds > 86400) {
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
    const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), value);
    if (error != std::errc{} || end != text->data() + text->size() || value < 0) {
        return makeError(ErrorCode::invalid_argument, "--" + std::string(name) + " must be a non-negative integer");
    }
    return value;
}

std::string deviceArg(const ParsedArgs& args) {
    return args.value("device").value_or("");
}

std::string shellQuote(const std::string& text) {
    std::string quoted = "\"";
    for (const char c : text) {
        if (c == '"') {
            quoted += "\\\"";
        } else {
            quoted += c;
        }
    }
    return quoted + "\"";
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

// 没有配对过手机时，需要设备的命令直接打开配对窗口，并把配对步骤交给用户（design.md §6.2）。
CommandOutcome needsPairing(const DaemonConnection& daemon, const std::string& rerun) {
    const auto opened = callDaemon(daemon, "pair.open", json::object(), 15s);
    CommandOutcome outcome;
    if (!opened.ok) {
        return failed(opened);
    }
    const auto code = opened.result.value("code", "");
    outcome.failure = makeError(ErrorCode::needs_user_action,
                                "No phone is paired with this PC; a pairing window is open on the PC screen (code " + code + ")");
    outcome.details.userSteps = {
        "在手机上打开 NetherLink，点“扫码连接”，扫描电脑屏幕上弹出窗口里的二维码",
        "无法扫码时（例如在模拟器里）点“输入配对码”，输入 " + code,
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

Result<CommandOutcome> runPair(const ParsedArgs&, Context& context) {
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    auto outcome = needsPairing(daemon.value(), "nlk devices");
    if (outcome.failure && outcome.failure->code == ErrorCode::needs_user_action) {
        outcome.failure->message = "A pairing window is open on the PC screen (code "
                                 + outcome.details.data.value("code", std::string()) + ")";
        outcome.details.then = "nlk wait device --timeout 300";
    }
    return outcome;
}

// ---- launch / stop / wait / status -------------------------------------------

Result<CommandOutcome> runLaunch(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 90);
    if (!timeout) {
        return std::move(timeout).error();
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

    json params{{"reuse", args.has("reuse")}};
    if (const auto world = args.value("world")) {
        params["world"]      = *world;
        params["world_name"] = *world;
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
    outcome.data["state_at"]  = response.result.value("state_at", 0);
    return outcome;
}

void humanStatus(const json& data, std::ostream& out) {
    const auto device = data.value("device", json::object());
    out << "device   " << device.value("name", "?") << (device.value("online", false) ? " (online)" : " (offline)") << '\n';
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

// ---- sync --------------------------------------------------------------------

// 上传分块：base64 后约 700 KiB，留在 1 MiB 的 mux 帧以内
constexpr std::size_t kSyncChunkBytes = 512U * 1024U;

Result<CommandOutcome> runSync(const ParsedArgs& args, Context& context) {
    auto timeout = timeoutArg(args, 90);
    if (!timeout) {
        return std::move(timeout).error();
    }
    const auto mode = args.value("reload").value_or("auto");
    const auto dir  = args.positionals.empty() ? std::string(".") : args.positionals.front();
    auto       packs = host::scanModDir(pathFromUtf8(dir));
    if (!packs) {
        return std::move(packs).error();
    }
    auto daemon = ensureDaemon(context);
    if (!daemon) {
        return std::move(daemon).error();
    }
    const auto device = deviceArg(args);

    const auto remote = deviceCall(daemon.value(), device, "sync.manifest", host::manifestRequest(packs.value()), 60s);
    if (wantsPairing(remote)) {
        return needsPairing(daemon.value(), commandLine("sync", args));
    }
    if (!remote.ok) {
        return failed(remote);
    }
    const auto plan = host::planSync(packs.value(), remote.result);
    json       data = host::toJson(plan);
    std::error_code ignored;
    data["dir"] = pathToUtf8(std::filesystem::weakly_canonical(pathFromUtf8(dir), ignored));
    if (args.has("dry-run")) {
        data["dry_run"] = true;
        CommandOutcome outcome;
        outcome.data = std::move(data);
        return outcome;
    }

    // 上传：整个文件读入后按块发送，手机收完最后一块校验指纹再替换原文件
    for (std::size_t index = 0; index < plan.packs.size(); ++index) {
        const auto& changes = plan.packs[index];
        const auto& pack    = packs.value()[index];
        for (const auto& file : changes.upload) {
            std::ifstream in(joinRelative(pack.dir, file.path), std::ios::binary);
            std::string   content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            ContentHasher hasher;
            hasher.update(asBytes(content));
            if (content.size() != file.size || hasher.hex() != file.hash) { // 读不出来时长度也对不上
                return makeError(ErrorCode::invalid_argument, pack.name + "/" + file.path + " changed while syncing",
                                 "Run nlk sync again once the files are saved");
            }
            std::size_t offset = 0;
            do {
                const auto length = std::min(kSyncChunkBytes, content.size() - offset);
                const auto sent   = deviceCall(daemon.value(), device, "sync.write",
                                               {{"type", pack.type}, {"name", pack.name}, {"path", file.path},
                                                {"offset", offset}, {"size", file.size}, {"hash", file.hash},
                                                {"data", toBase64(asBytes(std::string_view(content).substr(offset, length)))}},
                                               60s);
                if (!sent.ok) {
                    return failed(sent, commandLine("sync", args));
                }
                offset += length;
            } while (offset < content.size());
        }
        if (!changes.remove.empty()) {
            const auto removed = deviceCall(daemon.value(), device, "sync.delete",
                                            {{"type", pack.type}, {"name", pack.name}, {"paths", changes.remove}}, 60s);
            if (!removed.ok) {
                return failed(removed, commandLine("sync", args));
            }
        }
    }
    const auto committed = deviceCall(daemon.value(), device, "sync.commit", host::activePacks(packs.value()), 60s);
    if (!committed.ok) {
        return failed(committed, commandLine("sync", args));
    }
    data["active"] = committed.result.value("active", json::object());

    // 重载：auto 按变更类型选择；游戏不在世界里时跳过（下次 nlk launch 进世界时自然带上新文件）
    const auto kind = mode == "auto" ? plan.reload : mode;
    CommandOutcome outcome;
    if (kind == "none") {
        data["reload"] = {{"kind", "none"}};
        outcome.data   = std::move(data);
        return outcome;
    }
    const auto state = callDaemon(daemon.value(), "device.state", {{"device", device}}, 10s);
    const auto phase = state.ok ? state.result.value("state", json::object()).value("game", json::object()).value("phase", "none")
                                : std::string("unknown");
    if (phase != "in_world") {
        data["reload"] = {{"kind", kind}, {"skipped", true}, {"reason", "the game is not in a world (phase " + phase + "); the next nlk launch loads the synced files"}};
        outcome.data   = std::move(data);
        return outcome;
    }
    auto reloaded = reloadOnDevice(daemon.value(), device, kind, kind == "python" ? json(plan.pythonModules) : json::array(), timeout.value());
    reloaded.data["kind"] = kind;
    if (reloaded.failure) {
        // 文件已经同步完成，只是重载失败：带上同步结果
        data["reload"]          = {{"kind", kind}, {"error", reloaded.details.data}};
        reloaded.details.data   = std::move(data);
        return reloaded;
    }
    data["reload"]   = std::move(reloaded.data);
    outcome.data     = std::move(data);
    outcome.exitCode = reloaded.exitCode;
    return outcome;
}

void humanSync(const json& data, std::ostream& out) {
    for (const auto& pack : data.value("packs", json::array())) {
        out << pack.value("type", "") << " pack " << pack.value("name", "") << (pack.value("added", false) ? " (new)" : "") << ": "
            << pack.value("upload", json::array()).size() << " uploaded, " << pack.value("remove", json::array()).size() << " deleted\n";
    }
    for (const auto& pack : data.value("removed_packs", json::array())) {
        out << "removed " << pack.value("type", "") << " pack " << pack.value("name", "") << '\n';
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
    std::optional<std::regex> filter;
    if (const auto pattern = args.value("regex")) {
        try {
            filter = std::regex(*pattern, std::regex::ECMAScript);
        } catch (const std::regex_error& error) {
            return makeError(ErrorCode::invalid_argument, std::string("Invalid --regex: ") + error.what());
        }
    }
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
        const auto matched = callDaemon(daemon.value(), "logs.wait",
                                        {{"device", device}, {"after", after}, {"regex", *waitFor},
                                         {"timeout_ms", timeout.value().count()}},
                                        timeout.value() + kSlack);
        if (!matched.ok) {
            const auto next = matched.failure.data.is_object() ? matched.failure.data.value("next", after) : after;
            return failed(matched, "nlk logs --since " + std::to_string(next) + " --wait-for " + shellQuote(*waitFor));
        }
        CommandOutcome outcome;
        outcome.data = matched.result;
        return outcome;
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
    const auto grep  = args.value("grep");
    json       lines = json::array();
    for (const auto& line : response.result.value("lines", json::array())) {
        const auto text = line.value("text", "");
        if ((grep && text.find(*grep) == std::string::npos) || (filter && !std::regex_search(text, *filter))) {
            continue;
        }
        lines.push_back(line);
    }
    CommandOutcome outcome;
    outcome.data = {{"lines", std::move(lines)}, {"next", response.result.value("next", 0)},
                    {"last_seq", response.result.value("last_seq", 0)}, {"connected", response.result.value("connected", false)},
                    {"dropped", response.result.value("dropped", 0)}};
    return outcome;
}

void humanLogs(const json& data, std::ostream& out) {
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
    handlers.launch  = runLaunch;
    handlers.stop    = runStop;
    handlers.wait    = runWait;
    handlers.status  = runStatus;
    handlers.exec    = runExec;
    handlers.logs    = runLogs;
    handlers.call    = runCall;
    handlers.reload  = runReload;
    handlers.sync    = runSync;
    handlers.humanStatus = humanStatus;
    handlers.humanExec   = humanExec;
    handlers.humanLogs   = humanLogs;
    handlers.humanReload = humanReload;
    handlers.humanSync   = humanSync;
    return handlers;
}

} // namespace nl::cli
