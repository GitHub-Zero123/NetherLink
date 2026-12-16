#include "exit_codes.hpp"
#include "session_commands.hpp"
#include "netherlink/cli/app.hpp"
#include "netherlink/cli/spec.hpp"

#include <algorithm>
#include <sstream>

namespace nl::embedded {
std::string_view agentGuide() noexcept;
} // namespace nl::embedded

namespace nl::cli {

namespace {

constexpr int kSchemaVersion   = 1;
constexpr int kProtocolVersion = 1;

OptionSpec flag(std::string name, std::string help, const char shortName = 0) {
    OptionSpec spec;
    spec.name      = std::move(name);
    spec.shortName = shortName;
    spec.help      = std::move(help);
    return spec;
}

OptionSpec valued(
    std::string name, std::string valueName, std::string help, std::vector<std::string> choices = {},
    const char shortName = 0
) {
    OptionSpec spec;
    spec.name      = std::move(name);
    spec.shortName = shortName;
    spec.valueName = std::move(valueName);
    spec.help      = std::move(help);
    spec.choices   = std::move(choices);
    return spec;
}

OptionSpec timeoutOption(const std::string& defaultText) {
    return valued("timeout", "seconds", "Give up after this many seconds (default " + defaultText + ")");
}

PositionalSpec positional(
    std::string name, std::string help, const bool required = false, std::vector<std::string> choices = {}
) {
    return PositionalSpec{std::move(name), std::move(help), required, std::move(choices)};
}

// ---- 已实现的命令 ----------------------------------------------------------

Result<CommandOutcome> runVersion(const ParsedArgs&, Context&) {
    CommandOutcome outcome;
    outcome.data = {
        {"version", NETHERLINK_VERSION},
        {"protocol_version", kProtocolVersion},
        {"schema_version", kSchemaVersion},
        {"build_type", NETHERLINK_BUILD_TYPE},
        {"compiler", NETHERLINK_COMPILER},
    };
    return outcome;
}

void humanVersion(const nlohmann::json& data, std::ostream& out) {
    out << "nlk " << data.value("version", "") << " (protocol " << data.value("protocol_version", 0) << ", "
        << data.value("build_type", "") << ", " << data.value("compiler", "") << ")\n";
}

Result<CommandOutcome> runSchema(const ParsedArgs&, Context&) {
    CommandOutcome outcome;
    outcome.data = fullSchema();
    return outcome;
}

Result<CommandOutcome> runGuide(const ParsedArgs&, Context&) {
    CommandOutcome outcome;
    outcome.data = {{"format", "markdown"}, {"text", std::string(embedded::agentGuide())}};
    return outcome;
}

void humanGuide(const nlohmann::json& data, std::ostream& out) {
    out << data.value("text", "");
}

Result<CommandOutcome> runHelp(const ParsedArgs& args, Context&) {
    const CommandSpec* target = nullptr;
    if (!args.positionals.empty()) {
        target = findCommand(args.positionals.front());
        if (target == nullptr) {
            return makeError(
                ErrorCode::invalid_argument, "Unknown command '" + args.positionals.front() + "'", "Run `nlk help`"
            );
        }
    }
    CommandOutcome outcome;
    outcome.data = {{"usage", usageText(target)}};
    if (target != nullptr) {
        outcome.data["command"] = commandSchema(*target);
    }
    return outcome;
}

void humanHelp(const nlohmann::json& data, std::ostream& out) {
    out << data.value("usage", "");
}

// ---- 命令表 ----------------------------------------------------------------

std::vector<CommandSpec> buildCommands() {
    std::vector<CommandSpec> list;

    list.push_back({"version", "Show version and protocol information", {}, {}, "M0", runVersion, humanVersion});
    list.push_back(
        {"schema",
         "Describe every command, option, exit code and error code (machine-readable)",
         {},
         {},
         "M0",
         runSchema,
         {}}
    );
    list.push_back({"guide", "Print the usage guide for AI agents (Markdown)", {}, {}, "M0", runGuide, humanGuide});
    list.push_back(
        {"help",
         "Show usage for nlk or for one command",
         {},
         {positional("command", "Command to describe")},
         "M0",
         runHelp,
         humanHelp}
    );

    const auto session = sessionHandlers();
    list.push_back({"pair", "Open the pairing window on the PC screen; exits 10 with the steps for the user", {}, {}, "M1",
                    session.pair, {}});
    list.push_back({"devices", "List paired phones with online state and game phase", {}, {}, "M1", session.devices, {}});
    list.push_back(
        {"doctor",
         "Check firewall, network, app version, dev library and background-launch conditions",
         {},
         {},
         "M1",
         {},
         {}}
    );
    list.push_back(
        {"daemon",
         "Control the background daemon (started automatically by other commands)",
         {},
         {positional("action", "What to do (default status)", false, {"start", "stop", "status", "run"})},
         "M1",
         session.daemon,
         {}}
    );

    list.push_back(
        {"launch",
         "Launch the game on the phone and wait until it is in a world",
         {valued("world", "id", "World to enter (created if missing; default: the NetherLink test world)"),
          flag("reuse", "Return the running session when it is already in this world"),
          valued("wait", "state", "Return once this state is reached (default world)", {"process", "world", "none"}),
          timeoutOption("90")},
         {},
         "M1",
         session.launch,
         {}}
    );
    list.push_back({"stop", "Stop the game and wait until it has exited", {timeoutOption("30")}, {}, "M1", session.stop, {}});
    list.push_back(
        {"wait",
         "Wait until the phone is online, the game process is up, a world is entered, or the game exited",
         {valued("session", "id", "Only accept this game session"),
          valued("after", "epoch", "For world: only accept a world_epoch greater than this (after a reload)"),
          timeoutOption("90")},
         {positional("state", "State to wait for", true, {"device", "process", "world", "exited"})},
         "M1",
         session.wait,
         {}}
    );
    list.push_back({"status", "Show the phone, the game phase, world_epoch and the session timeline", {}, {}, "M1",
                    session.status, session.humanStatus});
    list.push_back(
        {"exec",
         "Run Python in the game on the client or server side; value, stdout and exception come back separately",
         {valued("side", "side", "Where to run the code (default client)", {"client", "server"}),
          valued("code", "python", "Code to run (single line)", {}, 'c'),
          valued("file", "path", "File whose contents to run", {}, 'f'),
          timeoutOption("30")},
         {positional("source", "'-' to read the code from stdin")},
         "M1",
         session.exec,
         session.humanExec}
    );
    {
        auto module       = valued("module", "name", "python only: reload just this module (repeatable); default: every loaded module whose file changed");
        module.repeatable = true;
        list.push_back(
            {"reload",
             "Hot-reload changed Python modules, or reload add-ons and the world and wait until it is entered again",
             {module, timeoutOption("90")},
             {positional("kind", "What to reload", true, {"python", "addons", "world"})},
             "M2",
             session.reload,
             session.humanReload}
        );
    }
    list.push_back(
        {"logs",
         "Read game logs by sequence cursor; with --wait-for, return as soon as a line matches",
         {valued("since", "seq", "Only lines after this sequence number (use the previous result's next)"),
          valued("limit", "n", "At most this many lines (default 200; without --since: the last n lines)"),
          valued("grep", "text", "Only lines containing this text"),
          valued("regex", "pattern", "Only lines matching this regular expression"),
          valued("wait-for", "regex", "Wait until a line matches (from --since, or from now); exit 5 on timeout"),
          timeoutOption("30")},
         {},
         "M1",
         session.logs,
         session.humanLogs}
    );
    list.push_back(
        {"call",
         "Call an agent RPC method on the phone directly",
         {valued("args", "json", "Parameters as a JSON object"),
          valued("args-file", "path", "File containing the parameters as a JSON object"),
          timeoutOption("30")},
         {positional("method", "Method name, for example agent.status", true)},
         "M1",
         session.call,
         {}}
    );
    list.push_back(
        {"shot",
         "Capture the game surface to an image file",
         {valued("output", "path", "Where to write the image", {}, 'o'),
          valued("scale", "factor", "Scale factor in (0, 1]"),
          valued("format", "format", "Image format (default png)", {"png", "jpg"})},
         {},
         "M2",
         {},
         {}}
    );
    list.push_back(
        {"sync",
         "Sync a mod directory to the phone (only changed files), then reload: python for .py-only changes, addons otherwise",
         {valued("reload", "mode", "auto (default): python when only .py files in behavior packs changed, addons for anything else, "
                                   "none when nothing changed; or force none / python / addons / world",
                 {"auto", "none", "python", "addons", "world"}),
          flag("dry-run", "Only report what would change"),
          timeoutOption("90")},
         {positional("dir", "A pack directory (with manifest.json) or a directory of packs; default: the current directory")},
         "M3",
         session.sync,
         session.humanSync}
    );
    list.push_back(
        {"test",
         "Run a test entry point and summarize its [NL_TEST] results",
         {valued("repeat", "n", "Run this many times"),
          valued("until", "regex", "Result line to wait for"),
          timeoutOption("60")},
         {positional("target", "Test file or case name", true)},
         "M3",
         {},
         {}}
    );
    return list;
}

nlohmann::json optionSchema(const OptionSpec& option) {
    nlohmann::json object{
        {"name", "--" + option.name},
        {"takes_value", !option.isFlag()},
        {"help", option.help},
        {"repeatable", option.repeatable},
    };
    if (option.shortName != 0) {
        object["short"] = std::string("-") + option.shortName;
    }
    if (!option.isFlag()) {
        object["value_name"] = option.valueName;
    }
    if (!option.choices.empty()) {
        object["choices"] = option.choices;
    }
    return object;
}

std::string optionSignature(const OptionSpec& option) {
    std::string text = option.shortName != 0 ? std::string("-") + option.shortName + ", " : "    ";
    text += "--" + option.name;
    if (!option.isFlag()) {
        text += " <" + option.valueName + ">";
    }
    return text;
}

void appendOptions(std::ostringstream& text, const std::vector<OptionSpec>& options) {
    std::size_t width = 0;
    for (const auto& option : options) {
        width = std::max(width, optionSignature(option).size());
    }
    for (const auto& option : options) {
        const auto signature = optionSignature(option);
        text << "  " << signature << std::string(width - signature.size() + 2, ' ') << option.help;
        if (!option.choices.empty()) {
            text << " [";
            for (std::size_t index = 0; index < option.choices.size(); ++index) {
                text << (index == 0 ? "" : "|") << option.choices[index];
            }
            text << "]";
        }
        text << '\n';
    }
}

} // namespace

const std::vector<OptionSpec>& globalOptions() {
    static const std::vector<OptionSpec> options{
        flag("json", "Print exactly one JSON object on stdout (or set NLK_JSON=1)"),
        valued("device", "id", "Target device name or id (optional when only one is online)", {}, 'd'),
        valued("request-id", "id", "Idempotency key (accepted but not yet honored: retries may run the command again)"),
        flag("help", "Show usage", 'h'),
        flag("version", "Show version information"),
    };
    return options;
}

const std::vector<CommandSpec>& commands() {
    static const std::vector<CommandSpec> list = buildCommands();
    return list;
}

const CommandSpec* findCommand(const std::string_view name) {
    const auto& list  = commands();
    const auto  found = std::find_if(list.begin(), list.end(), [name](const CommandSpec& spec) {
        return spec.name == name;
    });
    return found == list.end() ? nullptr : &*found;
}

nlohmann::json commandSchema(const CommandSpec& command) {
    nlohmann::json options = nlohmann::json::array();
    for (const auto& option : command.options) {
        options.push_back(optionSchema(option));
    }
    nlohmann::json positionals = nlohmann::json::array();
    for (const auto& item : command.positionals) {
        nlohmann::json object{{"name", item.name}, {"help", item.help}, {"required", item.required}};
        if (!item.choices.empty()) {
            object["choices"] = item.choices;
        }
        positionals.push_back(std::move(object));
    }
    return {
        {"name", command.name},
        {"summary", command.summary},
        {"available", command.available()},
        {"milestone", command.milestone},
        {"options", std::move(options)},
        {"positionals", std::move(positionals)},
    };
}

nlohmann::json fullSchema() {
    nlohmann::json globals = nlohmann::json::array();
    for (const auto& option : globalOptions()) {
        globals.push_back(optionSchema(option));
    }
    nlohmann::json list = nlohmann::json::array();
    for (const auto& command : commands()) {
        list.push_back(commandSchema(command));
    }
    nlohmann::json errors = nlohmann::json::array();
    for (const auto code : allErrorCodes()) {
        errors.push_back({{"code", std::string(toString(code))}, {"exit_code", exitCodeFor(code)}});
    }
    return {
        {"tool", "nlk"},
        {"version", NETHERLINK_VERSION},
        {"schema_version", kSchemaVersion},
        {"output_contract",
         {{"json_flag", "--json"},
          {"json_env", "NLK_JSON=1"},
          {"success", R"({"ok":true,"command":"<name>","data":{...},"elapsed_ms":0})"},
          {"failure", R"({"ok":false,"command":"<name>","error":{"code":"...","message":"...","hint":"...","retryable":false,"needs_user_action":false},"elapsed_ms":0})"},
          {"streaming", "Commands with --follow print one JSON object per line (NDJSON)"}}},
        {"global_options", std::move(globals)},
        {"exit_codes", exitCodeTable()},
        {"error_codes", std::move(errors)},
        {"commands", std::move(list)},
    };
}

std::string usageText(const CommandSpec* command) {
    std::ostringstream text;
    if (command == nullptr) {
        text << "nlk - drive Minecraft mods running on an Android phone from the PC\n\n"
             << "Usage: nlk [--json] [-d <device>] <command> [options]\n\nCommands:\n";
        std::size_t width = 0;
        for (const auto& item : commands()) {
            width = std::max(width, item.name.size());
        }
        for (const auto& item : commands()) {
            text << "  " << item.name << std::string(width - item.name.size() + 2, ' ') << item.summary;
            if (!item.available()) {
                text << " (planned: " << item.milestone << ")";
            }
            text << '\n';
        }
        text << "\nGlobal options:\n";
        appendOptions(text, globalOptions());
        text << "\nRun `nlk help <command>` for details, `nlk schema --json` for the machine-readable form,\n"
             << "and `nlk guide` for the AI agent workflow.\n";
        return text.str();
    }

    text << "Usage: nlk " << command->name;
    if (!command->options.empty()) {
        text << " [options]";
    }
    for (const auto& item : command->positionals) {
        text << (item.required ? " <" : " [") << item.name << (item.required ? ">" : "]");
    }
    text << "\n\n" << command->summary << '\n';
    if (!command->available()) {
        text << "\nNot available in this build (planned for " << command->milestone << ").\n";
    }
    if (!command->positionals.empty()) {
        text << "\nArguments:\n";
        for (const auto& item : command->positionals) {
            text << "  " << item.name << "  " << item.help;
            if (!item.choices.empty()) {
                text << " [";
                for (std::size_t index = 0; index < item.choices.size(); ++index) {
                    text << (index == 0 ? "" : "|") << item.choices[index];
                }
                text << "]";
            }
            text << '\n';
        }
    }
    if (!command->options.empty()) {
        text << "\nOptions:\n";
        appendOptions(text, command->options);
    }
    return text.str();
}

} // namespace nl::cli
