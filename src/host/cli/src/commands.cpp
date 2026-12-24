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

// MCDevTool 工程（.mcdev.json）的选项，与 mcdk run 相同
OptionSpec projectOption() {
    return valued("project", "dir", "MCDevTool project directory: .mcdev.json and its relative paths (default: the current directory)");
}

OptionSpec configOption() {
    return valued("config", "file", "MCDevTool config to read (default: <project>/.mcdev.json)");
}

OptionSpec setOption() {
    auto option       = valued("set", "key=value", "Override a .mcdev.json key, e.g. reset_world=true or world_folder_name=smoke (repeatable)");
    option.repeatable = true;
    return option;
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
    const auto shot = flag("shot", "Also capture the game after the request; returns a local image path");
    const auto screen = valued("screen", "name", "Full screen name, e.g. hud.hud_screen; actions require it on top");
    const auto observe = flag("observe", "Include the player and screen state after the actions");
    list.push_back({"observe", "Read the current world, player, screen stack, canvas, pixels and input support",
                    {shot, timeoutOption("10")}, {}, "M4", session.automation, {}});
    list.push_back({"ui", "Inspect the engine UI or click a visible control (not an Android system view)",
                    {screen, valued("path", "path", "Full control path or unique slash-delimited suffix"),
                     valued("text", "text", "Visible caption, exact match preferred over substring"),
                     flag("all", "Include non-interactive controls in tree"),
                     valued("depth", "n", "Tree depth from root (0..36)"),
                     valued("limit", "n", "Page size for tree/find (1..100, default 30; capped at 8 KiB)"),
                     valued("offset", "n", "Continue from the last page's next offset"),
                     shot, observe, timeoutOption("10")},
                    {positional("operation", "list screens; tree/find controls; inspect, click or wait for a target",
                                true, {"list", "tree", "find", "inspect", "click", "wait"})},
                    "M4", session.automation, {}});
    list.push_back({"input", "Send bounded input to the running game; automatic release",
                    {valued("duration", "ms", "Hold, move or key (1..5000 ms); swipe (16..3000 ms)"),
                     valued("unit", "unit", "tap/hold coordinates: relative (0..1, default), px or ui", {"relative", "px", "ui"}),
                     screen, shot, observe, timeoutOption("10")},
                    {positional("action", "tap/hold x y; swipe x y to_x to_y (relative); key binding; move direction; walk_to x z (direct, <=16 blocks); look pitch yaw; jump; back",
                                true, {"tap", "hold", "swipe", "key", "move", "walk_to", "look", "jump", "back"}),
                     {"args", "Action arguments. Move: forward, back, left or right. Look: degrees", false, {}, true}},
                    "M4", session.automation, {}});
    list.push_back({"act", "Run up to 32 actions on client ticks, stopping at the first failure; use wait_ui to assert effects",
                    {valued("file", "path", "JSON array or {actions:[...]}; '-' reads stdin", {}, 'f'),
                     valued("actions", "json", "Inline JSON steps: input actions, click, wait_ui or wait (duration_ms)"),
                     flag("cancel", "Cancel the running sequence and release held input"),
                     shot, observe, timeoutOption("10")},
                    {}, "M4", session.automation, {}});
    list.push_back({"pair", "Start pairing; shows a QR code on the desktop or terminal and a 6-digit code (exit 10)",
                    {flag("usb", "Also send the pairing request to the phone over USB (adb); the user confirms it on the phone. Turns the USB route on"),
                     valued("serial", "serial", "With --usb: only this adb device (see `adb devices`); default: every connected phone"),
                     flag("wait", "Keep the pairing window open and wait until pairing finishes (useful when the caller kills child processes on exit)"),
                     timeoutOption("300")},
                    {}, "M1", session.pair, session.humanPair});
    list.push_back(
        {"usb",
         "Optional USB route: keep `adb reverse` set up so a phone on a USB cable connects over it (falls back to Wi-Fi when unplugged)",
         {},
         {positional("action", "on: start using adb (remembered across restarts); off: stop and remove the reverse rules; default status", false,
                     {"status", "on", "off"})},
         "M1",
         session.usb,
         session.humanUsb}
    );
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
         {valued("world", "id", "World to enter (created from its nlk world settings if missing; default: the .mcdev.json world, else netherlink_test)"),
          flag("reuse", "Return the running session when it is already in this world"),
          flag("fresh", "Delete the world's data first (stopping the game if it is in that world) so it is generated anew"),
          flag("no-sync", "With a .mcdev.json project: do not sync its mods before launching"),
          projectOption(), configOption(), setOption(),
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
    list.push_back(
        {"profile",
         "Time the Python functions the game runs: sample for a while and list the costliest (only your mods by default)",
         {valued("side", "side", "Which thread to sample, or both at once (default client)", {"client", "server", "both"}),
          valued("seconds", "n", "How long to sample (default 10); with start, when to give up (default 60)"),
          valued("top", "n", "Functions to report per side, 1-500 (default 20)"),
          valued("sort", "order", "own time (default), total time including callees, or call count", {"own", "total", "calls"}),
          flag("all", "Include the game's own scripts, not just your mods")},
         {positional("action", "run (default) samples and reports; start and stop bracket what you do yourself", false,
                     {"run", "start", "stop"})},
         "M2",
         session.profile,
         session.humanProfile}
    );
    list.push_back(
        {"fps",
         "Read the frame rate of the running game, once or every second for a while",
         {valued("seconds", "n", "Keep reading this long and report the average and lowest (default 0: once)")},
         {},
         "M2",
         session.fps,
         session.humanFps}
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
          valued("limit", "n", "Records to scan before filtering (default 200, max 2000; without --since: the last n)"),
          valued("grep", "text", "Only lines containing this text"),
          valued("regex", "pattern", "Keep records matching this ECMAScript regex (combined with --grep and --wait-for)"),
          valued("exclude", "pattern", "Discard records matching this ECMAScript regex, even if included"),
          valued("mode", "mode", "auto (default): inline up to 50 lines and 8 KiB, otherwise return a JSONL file; "
                                 "file: always save; inline: force full output. Cache expires after 24h on next logs call",
                 {"auto", "inline", "file"}),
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
         "Capture the game screen to an image file on this PC; data.path is the file to read",
         {valued("output", "path", "Where to write the image (default .netherlink/shots/shot-<time>.<format> under the current directory)", {}, 'o'),
          valued("max-edge", "px", "Limit the longer edge of the image to this many pixels (default 960; never upscales)"),
          valued("scale", "factor", "Scale factor in (0, 1] instead of --max-edge"),
          valued("region", "l,t,w,h", "Only this part of the screen, as fractions 0-1 (e.g. 0,0,1,0.15 = top strip); cropped at full resolution before scaling"),
          valued("format", "format", "Image format (default png)", {"png", "jpg"}),
          valued("quality", "n", "JPEG quality 1-100 (default 85)"),
          timeoutOption("30")},
         {},
         "M2",
         session.shot,
         session.humanShot}
    );
    list.push_back(
        {"sync",
         "Sync a mod directory to the phone (only changed files), then reload: python for .py-only changes, addons otherwise",
         {valued("reload", "mode", "auto (default): python when only .py files in behavior packs changed, addons for anything else, "
                                   "none when nothing changed; or force none / python / addons / world",
                 {"auto", "none", "python", "addons", "world"}),
          valued("world", "id", "World whose enabled packs become these packs (default: the .mcdev.json world, else the world the game is in, else netherlink_test)"),
          projectOption(), configOption(), setOption(),
          valued("codec", "codec", "Compression of the upload stream (default zstd)", {"zstd", "none"}),
          flag("dry-run", "Only report what would change"),
          timeoutOption("90")},
         {[] {
             auto dirs     = positional("dir", "Pack directories (with manifest.json) or directories of packs, synced together; "
                                               "default: included_mod_dirs of .mcdev.json in the current directory, else the current directory");
             dirs.variadic = true;
             return dirs;
         }()},
         "M3",
         session.sync,
         session.humanSync}
    );
    {
        const std::vector<std::string> onOff{"true", "false"};
        list.push_back(
            {"world",
             "List, create, remove or reset worlds on the phone; each world has its own settings and enabled packs",
             {valued("name", "text", "create: display name (default: the id)"),
              valued("seed", "seed", "create: world seed (default: random)"),
              valued("type", "type", "create: world type (default flat)", {"flat", "infinite", "old"}),
              valued("mode", "mode", "create: game mode (default creative)", {"creative", "survival", "adventure"}),
              valued("difficulty", "level", "create: difficulty (default peaceful)", {"peaceful", "easy", "normal", "hard"}),
              valued("cheats", "bool", "create: allow cheats (default true)", onOff),
              valued("keep-inventory", "bool", "create: keep inventory on death (default true)", onOff),
              valued("daylight-cycle", "bool", "create: day/night cycle (default true)", onOff),
              valued("weather-cycle", "bool", "create: weather cycle (default true)", onOff),
              valued("mob-spawn", "bool", "create: spawn mobs (default true)", onOff)},
             {positional("action", "What to do", true, {"list", "create", "remove", "reset"}),
              [] {
                  auto ids     = positional("id", "World id (letters, digits, '_', '-', '.'); remove and reset accept several");
                  ids.variadic = true;
                  return ids;
              }()},
             "M3",
             session.world,
             session.humanWorld}
        );
    }
    list.push_back(
        {"test",
         "Run test code in the game and collect its [NL_TEST] {\"case\":..,\"ok\":..} result lines until {\"done\":true}",
         {valued("side", "side", "Where to run the code (default server)", {"client", "server"}),
          valued("code", "python", "Test code to run (single line)", {}, 'c'),
          valued("repeat", "n", "Run this many times and report flaky results (default 1)"),
          valued("until", "regex", "Finish when a log line matches this instead of waiting for {\"done\":true}"),
          timeoutOption("60")},
         {positional("file", "Test file to run ('-' for stdin)")},
         "M3",
         session.test,
         session.humanTest}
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
        nlohmann::json object{{"name", item.name}, {"help", item.help}, {"required", item.required}, {"variadic", item.variadic}};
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
        text << (item.required ? " <" : " [") << item.name << (item.required ? ">" : "]") << (item.variadic ? "..." : "");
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
