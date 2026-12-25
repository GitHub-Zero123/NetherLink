#include "netherlink/cli/app.hpp"

#include "exit_codes.hpp"
#include "output.hpp"
#include "netherlink/host/control.hpp"
#include "netherlink/host/daemon.hpp"
#include "netherlink/host/local_machine.hpp"

#include <chrono>
#include <exception>

namespace nl::cli {

namespace {

bool envJson(const Environment& environment) {
    if (!environment.get) {
        return false;
    }
    const auto value = environment.get("NLK_JSON");
    return value && !value->empty() && *value != "0" && *value != "false";
}

// 解析失败时仍要尽量识别 --json，保证 agent 拿到的错误也是 JSON。
bool rawArgsWantJson(const std::span<const std::string> args) {
    for (const auto& arg : args) {
        if (arg == "--") {
            break;
        }
        if (arg == "--json") {
            return true;
        }
    }
    return false;
}

} // namespace

int run(
    const std::span<const std::string> args, std::ostream& out, std::ostream& err, const Environment& environment
) {
    const auto started = std::chrono::steady_clock::now();
    const auto elapsed = [started] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    };

    auto parsed = parseArgs(args);
    if (!parsed) {
        OutputOptions options{rawArgsWantJson(args) || envJson(environment), elapsed()};
        writeFailure(out, err, {}, parsed.error(), options);
        return exitCodeFor(parsed.error().code);
    }
    ParsedArgs invocation = std::move(parsed).value();

    Context context;
    context.json        = invocation.has("json") || envJson(environment);
    context.environment = &environment;

    // 全局开关改写为对应命令：--version → version；--help → help [command]；无命令 → help。
    if (invocation.has("version") && invocation.command.empty()) {
        invocation.command = "version";
    } else if (invocation.has("help") || invocation.command.empty()) {
        if (!invocation.command.empty()) {
            invocation.positionals = {invocation.command};
        } else {
            invocation.positionals.clear();
        }
        invocation.command = "help";
    }

    const CommandSpec* command = findCommand(invocation.command);
    if (command == nullptr) {
        const auto error = makeError(ErrorCode::internal_error, "Command table is missing '" + invocation.command + "'");
        writeFailure(out, err, invocation.command, error, {context.json, elapsed()});
        return exitCodeFor(error.code);
    }

    if (!command->available()) {
        const auto error = makeError(
            ErrorCode::not_implemented,
            "`nlk " + command->name + "` is planned for " + command->milestone + " and is not available in this build",
            "Run `nlk schema --json` to see which commands are available"
        );
        writeFailure(out, err, command->name, error, {context.json, elapsed()});
        return exitCodeFor(error.code);
    }

    // An invocation may issue several RPCs. Report it once, without command arguments,
    // using only a daemon already reached by the actual command.
    std::optional<host::DaemonInfo> observed;
    nlohmann::json                  activity;
    auto                            publish = [&] {
        try {
            (void)host::controlCall(
                observed->port,
                observed->token,
                "activity.record",
                activity,
                std::chrono::milliseconds(75)
            );
        } catch (const std::exception&) { /* Observers must not change the CLI result. */
        }
    };
    // The web console (server/) polls through this program, the desktop in its own process.
    const bool workbench = environment.desktop || (environment.get && environment.get("NLK_ACTOR") == "WEB");
    if (command->name != "daemon"
        && !(workbench && (command->name == "logs" || command->name == "devices" || command->name == "fps"))) {
        context.onConnected = [&](const host::DaemonInfo& info) {
            if (observed) return;
            auto actor = environment.desktop ? std::string("GUI") : std::string("CLI");
            if (!environment.desktop && environment.get) {
                auto tag = environment.get("NLK_ACTOR");
                if (tag && !tag->empty() && tag->size() <= 32
                    && tag->find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
                           == std::string::npos)
                    actor = *tag;
            }
            activity = {
                {"id", host::randomHex(12)},
                {"actor", actor},
                {"command", command->name},
                {"device", invocation.value("device").value_or("")}
            };
            observed = info;
            publish();
        };
    }
    Result<CommandOutcome> outcome = makeError(ErrorCode::internal_error, "Command did not run");
    try {
        outcome = command->handler(invocation, context);
    } catch (const std::exception& exception) {
        outcome = makeError(ErrorCode::internal_error, std::string("Unhandled exception: ") + exception.what());
    }

    if (observed) {
        activity["ms"]   = elapsed().count();
        activity["exit"] = !outcome                ? exitCodeFor(outcome.error().code)
                         : outcome.value().failure ? exitCodeFor(outcome.value().failure->code)
                                                   : outcome.value().exitCode;
        publish();
    }
    if (!outcome) {
        writeFailure(out, err, command->name, outcome.error(), {context.json, elapsed()});
        return exitCodeFor(outcome.error().code);
    }
    if (const auto& failure = outcome.value().failure) {
        auto details = outcome.value().details;
        if (details.data.is_null() && !outcome.value().data.empty()) {
            details.data = outcome.value().data;
        }
        writeFailure(out, err, command->name, *failure, {context.json, elapsed()}, details);
        return exitCodeFor(failure->code);
    }
    writeSuccess(out, command->name, outcome.value().data, command->human, {context.json, elapsed()});
    return outcome.value().exitCode;
}

} // namespace nl::cli
