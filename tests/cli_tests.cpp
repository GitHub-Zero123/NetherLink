#include "netherlink/cli/app.hpp"
#include "automation.hpp"
#include "test_support.hpp"

#include <nlohmann/json.hpp>

#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct RunResult {
    int         exitCode = 0;
    std::string out;
    std::string err;
};

RunResult runCli(std::vector<std::string> args, std::map<std::string, std::string> env = {}) {
    std::ostringstream          out;
    std::ostringstream          err;
    const nl::cli::Environment environment{[env](const std::string_view name) -> std::optional<std::string> {
        const auto found = env.find(std::string(name));
        return found == env.end() ? std::nullopt : std::optional<std::string>(found->second);
    }};
    const int code = nl::cli::run(args, out, err, environment);
    return {code, out.str(), err.str()};
}

// JSON 模式下 stdout 必须恰好是一个 JSON 对象（加一个换行），stderr 必须为空。
nlohmann::json singleJson(const RunResult& result) {
    CHECK(result.err.empty());
    CHECK(!result.out.empty() && result.out.back() == '\n');
    CHECK(result.out.find('\n') == result.out.size() - 1);
    auto parsed = nlohmann::json::parse(result.out, nullptr, false);
    CHECK(parsed.is_object());
    return parsed;
}

void versionJson() {
    const auto result = runCli({"version", "--json"});
    CHECK(result.exitCode == 0);
    const auto json = singleJson(result);
    CHECK(json["ok"] == true);
    CHECK(json["command"] == "version");
    CHECK(json["data"]["protocol_version"] == 1);
    CHECK(json.contains("elapsed_ms"));

    // 环境变量开启 JSON；全局 --version 改写为 version 命令
    const auto viaEnv = runCli({"--version"}, {{"NLK_JSON", "1"}});
    CHECK(singleJson(viaEnv)["command"] == "version");
}

void humanModeSeparatesStreams() {
    const auto ok = runCli({"version"});
    CHECK(ok.exitCode == 0);
    CHECK(ok.out.rfind("nlk ", 0) == 0);
    CHECK(ok.err.empty());

    const auto bad = runCli({"bogus"});
    CHECK(bad.exitCode == 2);
    CHECK(bad.out.empty());
    CHECK(bad.err.find("error[invalid_argument]") != std::string::npos);
}

void usageErrorsAreJsonWhenRequested() {
    const auto unknownCommand = singleJson(runCli({"--json", "bogus"}));
    CHECK(unknownCommand["ok"] == false);
    CHECK(unknownCommand["error"]["code"] == "invalid_argument");

    const auto badChoice = runCli({"launch", "--wait", "forever", "--json"});
    CHECK(badChoice.exitCode == 2);
    CHECK(singleJson(badChoice)["error"]["code"] == "invalid_argument");

    const auto missingValue = runCli({"--json", "exec", "--side"});
    CHECK(missingValue.exitCode == 2);

    const auto duplicate = runCli({"--json", "exec", "--side", "client", "--side", "server"});
    CHECK(duplicate.exitCode == 2);

    const auto missingPositional = runCli({"--json", "reload"});
    CHECK(missingPositional.exitCode == 2);

    const auto badPositional = runCli({"--json", "reload", "everything"});
    CHECK(badPositional.exitCode == 2);

    const auto flagWithValue = runCli({"--json", "launch", "--reuse=yes"});
    CHECK(flagWithValue.exitCode == 2);

    // --module 只用于 python；在连接 daemon 之前就报用法错误
    const auto moduleOnWorld = runCli({"--json", "reload", "world", "--module", "a.b"});
    CHECK(moduleOnWorld.exitCode == 2);
    CHECK(singleJson(moduleOnWorld)["error"]["code"] == "invalid_argument");
    const auto badKind = runCli({"--json", "reload", "everything"});
    CHECK(badKind.exitCode == 2);

    // sync 先扫描本地目录，目录不对时不连接 daemon
    const auto noMod = runCli({"--json", "sync", "no_such_mod_dir_for_tests"});
    CHECK(noMod.exitCode == 2);
    CHECK(singleJson(noMod)["error"]["code"] == "invalid_argument");
    const auto badReload = runCli({"--json", "sync", "--reload", "sometimes"});
    CHECK(badReload.exitCode == 2);

    // world：缺 id、选项用错子命令、--fresh 与 --reuse 同用，都在连接 daemon 之前报用法错误
    CHECK(runCli({"--json", "world", "create"}).exitCode == 2);
    CHECK(runCli({"--json", "world", "list", "--seed", "1"}).exitCode == 2);
    CHECK(runCli({"--json", "world", "create", "w", "--type", "cube"}).exitCode == 2);
    CHECK(runCli({"--json", "world", "explode", "w"}).exitCode == 2);
    CHECK(runCli({"--json", "launch", "--fresh", "--reuse"}).exitCode == 2);

    // shot / test 的参数在连接 daemon 之前检查
    CHECK(runCli({"--json", "shot", "--scale", "2"}).exitCode == 2);
    CHECK(runCli({"--json", "shot", "--scale", "0.5", "--max-edge", "800"}).exitCode == 2); // 二选一
    CHECK(runCli({"--json", "shot", "--max-edge", "8"}).exitCode == 2);
    for (const auto* region : {"0,0,1", "0,0,1,1,1", "a,0,1,1", "0.5,0,0.6,1", "0,0,0,1", "-0.1,0,0.5,0.5", "0,0,1,1,"}) {
        CHECK(runCli({"--json", "shot", "--region", region}).exitCode == 2);
    }
    CHECK(runCli({"--json", "shot", "--format", "gif"}).exitCode == 2);
    CHECK(runCli({"--json", "shot", "--quality", "0"}).exitCode == 2);
    CHECK(runCli({"--json", "test"}).exitCode == 2);                          // 没有测试代码
    CHECK(runCli({"--json", "test", "-c", "x", "a.py"}).exitCode == 2);      // 两种来源
    CHECK(runCli({"--json", "test", "-c", "x", "--repeat", "0"}).exitCode == 2);
    CHECK(runCli({"--json", "test", "-c", "x", "--until", "("}).exitCode == 2);
    CHECK(runCli({"--json", "test", "no_such_test_file.py"}).exitCode == 2);

    // 多目录：任何一个不对都在连接 daemon 之前报错；.mcdev.json 显式指定却找不到也一样
    CHECK(runCli({"--json", "sync", ".", "no_such_mod_dir_for_tests"}).exitCode == 2);
    CHECK(runCli({"--json", "sync", "--config", "no_such_config.json"}).exitCode == 2);
    CHECK(runCli({"--json", "launch", "--set", "reset_world=true"}).exitCode == 2); // 当前目录没有 .mcdev.json
    CHECK(runCli({"--json", "launch", "--project", "no_such_project_dir"}).exitCode == 2);
    CHECK(runCli({"--json", "pair", "--timeout", "10"}).exitCode == 2);
    CHECK(runCli({"--json", "pair", "--wait", "--timeout", "0"}).exitCode == 2);
}

void plannedCommandsReportNotImplemented() {
    // 参数合法时，计划中的命令返回 not_implemented（退出码 1），不是用法错误
    const auto result = runCli({"--json", "doctor"});
    CHECK(result.exitCode == 1);
    const auto json = singleJson(result);
    CHECK(json["error"]["code"] == "not_implemented");
    CHECK(json["command"] == "doctor");
}

void schemaDescribesEverything() {
    const auto result = runCli({"schema", "--json"});
    CHECK(result.exitCode == 0);
    const auto schema = singleJson(result)["data"];
    CHECK(schema["tool"] == "nlk");
    CHECK(schema["schema_version"] == 1);

    std::map<std::string, bool> available;
    for (const auto& command : schema["commands"]) {
        available[command["name"].get<std::string>()] = command["available"].get<bool>();
    }
    CHECK(available.at("version"));
    CHECK(available.at("schema"));
    CHECK(available.at("guide"));
    CHECK(available.at("launch"));
    CHECK(available.at("pair"));
    CHECK(available.at("exec"));
    CHECK(available.at("reload"));
    CHECK(available.at("sync"));
    CHECK(available.at("shot"));
    CHECK(available.at("test"));
    for (auto command : {"observe", "ui", "input", "act"}) {
        CHECK(available.at(command));
    }
    CHECK(!available.at("doctor"));
    CHECK(available.count("logs") == 1);

    bool hasUserActionCode = false;
    for (const auto& exit : schema["exit_codes"]) {
        hasUserActionCode = hasUserActionCode || exit["code"] == 10;
    }
    CHECK(hasUserActionCode);

    for (const auto& error : schema["error_codes"]) {
        if (error["code"] == "device_offline") {
            CHECK(error["exit_code"] == 3);
        }
        if (error["code"] == "needs_user_action") {
            CHECK(error["exit_code"] == 10);
        }
    }
}

void helpAndGuide() {
    const auto overview = runCli({});
    CHECK(overview.exitCode == 0);
    CHECK(overview.out.find("Commands:") != std::string::npos);

    const auto commandHelp = runCli({"exec", "--help"});
    CHECK(commandHelp.exitCode == 0);
    CHECK(commandHelp.out.find("Usage: nlk exec") != std::string::npos);
    CHECK(commandHelp.out.find("--side <side>") != std::string::npos);

    const auto helpJson = singleJson(runCli({"help", "logs", "--json"}));
    CHECK(helpJson["data"]["command"]["name"] == "logs");

    const auto guide = singleJson(runCli({"guide", "--json"}));
    CHECK(guide["data"]["format"] == "markdown");
    CHECK(guide["data"]["text"].get<std::string>().find("nlk schema --json") != std::string::npos);
}

void automationCommands() {
    const auto params = [](std::vector<std::string> argv) {
        auto parsed = nl::cli::parseArgs(argv);
        CHECK(parsed.ok());
        return nl::cli::automationParams(parsed.value()).value();
    };
    auto look = params({"input", "look", "-15.5", "-90", "--observe"});
    CHECK(look["actions"][0]["pitch"] == -15.5 && look["actions"][0]["yaw"] == -90 && look["observe"] == true);
    CHECK(params({"input", "tap", "5e-1", "0.25"})["actions"][0]["x"] == 0.5);
    CHECK(runCli({"observe", "--timeout", "nan", "--json"}).exitCode == 2);
    CHECK(runCli({"shot", "--region", "nan,0,1,1", "--json"}).exitCode == 2);
    CHECK(runCli({"shot", "--scale", "0.5junk", "--json"}).exitCode == 2);
    auto tap = params({"input", "tap", "65", "37", "--unit", "ui"});
    CHECK(tap["actions"][0]["unit"] == "ui");
    CHECK(params({"input", "walk_to", "-3.5", "8"})["actions"][0]["x"] == -3.5);
    auto swipe = params({"input", "swipe", "0", "0.1", "0.4", "1", "--duration", "300"});
    CHECK(swipe["actions"][0]["to_x"] == 0.4 && swipe["actions"][0]["duration_ms"] == 300);
    auto click = params({"ui", "click", "--text", "主线关卡", "--screen", "hud.hud_screen"});
    CHECK(click["op"] == "act" && click["actions"][0]["text"] == "主线关卡");
    CHECK(params({"ui", "wait", "--path", "panel/button"})["actions"][0]["type"] == "wait_ui");
    CHECK(params({"ui", "tree", "--all", "--limit", "8"})["limit"] == 8);
    CHECK(params({"act", "--actions", R"({"actions":[{"type":"jump"}]})"})["actions"].size() == 1);
    CHECK(params({"act", "--cancel"})["op"] == "cancel");
    for (auto argv : std::vector<std::vector<std::string>>{
             {"ui", "click"}, {"ui", "wait"}, {"ui", "list", "--text", "oops"}, {"ui", "tree", "--limit", "101"},
             {"input", "look", "-91", "0"}, {"input", "tap", "nan", "0.2"}, {"input", "tap", "1.1", "0"},
             {"input", "move", "forward", "--duration", "5001"}, {"input", "swipe", "0", "0", "1"},
             {"input", "hold", "0.8"}, {"act", "--actions", "[]"}, {"act", "--cancel", "-f", "ignored"}}) {
        argv.push_back("--json");
        const auto response = runCli(argv);
        CHECK(response.exitCode == 2);
        CHECK(singleJson(response)["error"]["code"] == "invalid_argument");
    }
}

void exitCodeMapping() {
    using nl::ErrorCode;
    CHECK(nl::cli::exitCodeFor(ErrorCode::invalid_argument) == 2);
    CHECK(nl::cli::exitCodeFor(ErrorCode::device_offline) == 3);
    CHECK(nl::cli::exitCodeFor(ErrorCode::transport_not_available) == 3);
    CHECK(nl::cli::exitCodeFor(ErrorCode::game_not_running) == 4);
    CHECK(nl::cli::exitCodeFor(ErrorCode::timeout) == 5);
    CHECK(nl::cli::exitCodeFor(ErrorCode::python_exception) == 6);
    CHECK(nl::cli::exitCodeFor(ErrorCode::needs_user_action) == 10);
    CHECK(nl::cli::exitCodeFor(ErrorCode::not_implemented) == 1);
}

void doubleDashStopsOptions() {
    // "--" 之后的 "--json" 是位置参数，不是开关
    const auto literal = nl::cli::parseArgs(std::vector<std::string>{"exec", "--", "--json"});
    CHECK(literal.ok());
    CHECK(literal.value().positionals == std::vector<std::string>{"--json"});
    CHECK(!literal.value().has("json"));

    const auto stdinSource = nl::cli::parseArgs(std::vector<std::string>{"exec", "-"});
    CHECK(stdinSource.ok());
    CHECK(stdinSource.value().positionals == std::vector<std::string>{"-"});

    // exec 只接受一个位置参数
    CHECK(!nl::cli::parseArgs(std::vector<std::string>{"exec", "-", "extra"}).ok());
}

} // namespace

int main() {
    versionJson();
    humanModeSeparatesStreams();
    usageErrorsAreJsonWhenRequested();
    plannedCommandsReportNotImplemented();
    schemaDescribesEverything();
    helpAndGuide();
    automationCommands();
    exitCodeMapping();
    doubleDashStopsOptions();
    return nl::test::finish("cli_tests");
}
