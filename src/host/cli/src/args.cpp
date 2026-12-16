#include "netherlink/cli/app.hpp"

#include <algorithm>

namespace nl::cli {

bool ParsedArgs::has(const std::string_view name) const {
    return options.find(name) != options.end();
}

std::optional<std::string> ParsedArgs::value(const std::string_view name) const {
    const auto found = options.find(name);
    if (found == options.end() || found->second.empty()) {
        return std::nullopt;
    }
    return found->second.back();
}

namespace {

Error usage(std::string message, const std::string_view command) {
    return makeError(
        ErrorCode::invalid_argument,
        std::move(message),
        command.empty() ? "Run `nlk help`" : "Run `nlk help " + std::string(command) + "`"
    );
}

const OptionSpec* findLong(const std::vector<OptionSpec>& specs, const std::string_view name) {
    const auto found =
        std::find_if(specs.begin(), specs.end(), [name](const OptionSpec& spec) { return spec.name == name; });
    return found == specs.end() ? nullptr : &*found;
}

const OptionSpec* findShort(const std::vector<OptionSpec>& specs, const char name) {
    const auto found =
        std::find_if(specs.begin(), specs.end(), [name](const OptionSpec& spec) { return spec.shortName == name; });
    return found == specs.end() ? nullptr : &*found;
}

bool isChoice(const std::vector<std::string>& choices, const std::string_view value) {
    return choices.empty() || std::find(choices.begin(), choices.end(), value) != choices.end();
}

std::string joinChoices(const std::vector<std::string>& choices) {
    std::string text;
    for (const auto& choice : choices) {
        if (!text.empty()) {
            text += "|";
        }
        text += choice;
    }
    return text;
}

} // namespace

Result<ParsedArgs> parseArgs(const std::span<const std::string> args) {
    ParsedArgs         parsed;
    const CommandSpec* command          = nullptr;
    bool               optionsTerminated = false;

    const auto resolve = [&](const auto& finder, const auto key) -> const OptionSpec* {
        if (command != nullptr) {
            if (const auto* spec = finder(command->options, key)) {
                return spec;
            }
        }
        return finder(globalOptions(), key);
    };

    for (std::size_t index = 0; index < args.size(); ++index) {
        const std::string& token = args[index];

        // Negative pitch, yaw and key codes are positional values, not grouped short options.
        const bool inputNumber = parsed.command == "input" && !parsed.positionals.empty() && token.size() > 1 &&
                                 token[0] == '-' && ((token[1] >= '0' && token[1] <= '9') || token[1] == '.');
        const bool isOption = !optionsTerminated && !inputNumber && token.size() > 1 && token[0] == '-';
        if (!optionsTerminated && token == "--") {
            optionsTerminated = true;
            continue;
        }
        if (!isOption) {
            if (command == nullptr && parsed.command.empty()) {
                command = findCommand(token);
                if (command == nullptr) {
                    return usage("Unknown command '" + token + "'", {});
                }
                parsed.command = token;
            } else {
                parsed.positionals.push_back(token);
            }
            continue;
        }

        // 解析 --name[=value] 与 -x
        const OptionSpec* spec = nullptr;
        std::optional<std::string> inlineValue;
        std::string                display;
        if (token.rfind("--", 0) == 0) {
            std::string name = token.substr(2);
            if (const auto equals = name.find('='); equals != std::string::npos) {
                inlineValue = name.substr(equals + 1);
                name.resize(equals);
            }
            display = "--" + name;
            spec    = resolve(findLong, std::string_view(name));
        } else {
            if (token.size() != 2) {
                return usage("Combined short options are not supported: '" + token + "'", parsed.command);
            }
            display = token;
            spec    = resolve(findShort, token[1]);
        }
        if (spec == nullptr) {
            return usage("Unknown option '" + display + "'", parsed.command);
        }

        std::string value;
        if (spec->isFlag()) {
            if (inlineValue) {
                return usage("Option '" + display + "' does not take a value", parsed.command);
            }
        } else if (inlineValue) {
            value = *inlineValue;
        } else {
            if (index + 1 >= args.size()) {
                return usage("Option '" + display + "' requires a value <" + spec->valueName + ">", parsed.command);
            }
            value = args[++index];
        }

        if (!spec->isFlag() && !isChoice(spec->choices, value)) {
            return usage(
                "Invalid value '" + value + "' for '" + display + "' (expected " + joinChoices(spec->choices) + ")",
                parsed.command
            );
        }

        auto& values = parsed.options[spec->name];
        if (!values.empty() && !spec->repeatable) {
            return usage("Option '" + display + "' was given more than once", parsed.command);
        }
        values.push_back(std::move(value));
    }

    if (command != nullptr && !parsed.has("help")) {
        const bool variadic = !command->positionals.empty() && command->positionals.back().variadic;
        if (!variadic && parsed.positionals.size() > command->positionals.size()) {
            return usage("Too many arguments for '" + parsed.command + "'", parsed.command);
        }
        for (std::size_t index = 0; index < command->positionals.size(); ++index) {
            const auto& positional = command->positionals[index];
            if (index >= parsed.positionals.size()) {
                if (positional.required) {
                    return usage("Missing required argument <" + positional.name + ">", parsed.command);
                }
                continue;
            }
            if (positional.variadic) {
                for (std::size_t rest = index; rest < parsed.positionals.size(); ++rest) {
                    if (!isChoice(positional.choices, parsed.positionals[rest])) {
                        return usage("Invalid value '" + parsed.positionals[rest] + "' for <" + positional.name + "> (expected "
                                         + joinChoices(positional.choices) + ")",
                                     parsed.command);
                    }
                }
                continue;
            }
            if (!isChoice(positional.choices, parsed.positionals[index])) {
                return usage(
                    "Invalid value '" + parsed.positionals[index] + "' for <" + positional.name + "> (expected "
                        + joinChoices(positional.choices) + ")",
                    parsed.command
                );
            }
        }
    }
    return parsed;
}

} // namespace nl::cli
