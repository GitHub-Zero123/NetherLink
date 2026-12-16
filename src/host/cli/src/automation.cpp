#include "automation.hpp"

#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace nl::cli {
namespace {

using json = nlohmann::json;

Error invalid(std::string message) {
    return makeError(ErrorCode::invalid_argument, std::move(message));
}

template <typename T>
Result<T> number(const std::string& text, T low, T high, const char* field) {
    T value{};
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size() || !std::isfinite(value) || value < low || value > high) {
        return invalid(std::string("Invalid ") + field + "; expected " + std::to_string(low) + ".." + std::to_string(high));
    }
    return value;
}

Result<json> readActions(const ParsedArgs& args) {
    std::string text;
    if (const auto path = args.value("file")) {
        std::ifstream file;
        if (*path != "-") {
            file.open(std::filesystem::path(std::u8string(path->begin(), path->end())), std::ios::binary);
            if (!file) {
                return invalid("Cannot read " + *path);
            }
        }
        std::istream& source = *path == "-" ? std::cin : file;
        text.resize(65537);
        source.read(text.data(), static_cast<std::streamsize>(text.size()));
        if (source.bad()) {
            return invalid("Failed to read actions");
        }
        text.resize(static_cast<std::size_t>(source.gcount()));
    } else {
        text = args.value("actions").value_or("");
    }
    if (text.size() > 65536) {
        return invalid("Action JSON must not exceed 64 KiB");
    }
    auto actions = json::parse(text, nullptr, false);
    if (actions.is_object() && actions.size() == 1 && actions.contains("actions")) {
        auto list = std::move(actions.at("actions"));
        actions = std::move(list);
    }
    if (!actions.is_array() || actions.empty() || actions.size() > 32) {
        return invalid("Give a JSON array of 1..32 actions, or an object containing only actions");
    }
    for (const auto& step : actions) {
        if (!step.is_object() || !step.contains("type") || !step["type"].is_string()) {
            return invalid("Every action needs a string type");
        }
    }
    return actions;
}

Result<json> inputStep(const ParsedArgs& args) {
    const auto& values = args.positionals;
    const auto& op = values.front();
    const bool point = op == "tap" || op == "hold";
    const bool look = op == "look";
    const bool swipe = op == "swipe";
    const bool walk = op == "walk_to";
    const std::size_t count = swipe ? 4 : (point || look || walk ? 2 : (op == "key" || op == "move" ? 1 : 0));
    if (values.size() != count + 1) {
        return invalid(op + " expects " + std::to_string(count) + " argument(s)");
    }
    if (args.has("unit") && !point) {
        return invalid("--unit requires a coordinate action");
    }
    json step{{"type", op}};
    if (walk) {
        auto x = number(values[1], -30000000.0, 30000000.0, "x");
        auto z = number(values[2], -30000000.0, 30000000.0, "z");
        if (!x || !z) return x ? z.error() : x.error();
        step["x"] = x.value();
        step["z"] = z.value();
    } else if (swipe) {
        std::size_t i = 1;
        for (auto key : {"x", "y", "to_x", "to_y"}) {
            auto v = number(values[i++], 0.0, 1.0, key);
            if (!v) return v.error();
            step[key] = v.value();
        }
    } else if (point || look) {
        const auto unit = args.value("unit").value_or("relative");
        const double maxCoord = unit == "relative" ? 1.0 : 65535.0;
        auto first = number(values[1], look ? -90.0 : 0.0, look ? 90.0 : maxCoord, look ? "pitch" : "x");
        auto second = number(values[2], look ? -180.0 : 0.0, look ? 180.0 : maxCoord, look ? "yaw" : "y");
        if (!first || !second) {
            return first ? second.error() : first.error();
        }
        step[look ? "pitch" : "x"] = first.value();
        step[look ? "yaw" : "y"] = second.value();
        if (point) {
            step["unit"] = unit;
        }
    } else if (op == "move") {
        if (values[1] != "forward" && values[1] != "back" && values[1] != "left" && values[1] != "right") {
            return invalid("move expects forward, back, left or right");
        }
        step["direction"] = values[1];
    } else if (op == "key") {
        step["key"] = values[1];
    }
    if (auto ms = args.value("duration")) {
        if (op != "hold" && op != "move" && op != "key" && !swipe) {
            return invalid("--duration applies only to hold, swipe, move or key");
        }
        auto duration = number(*ms, swipe ? 16 : 1, swipe ? 3000 : 5000, "duration");
        if (!duration) return duration.error();
        step["duration_ms"] = duration.value();
    }
    if (auto screen = args.value("screen")) {
        step["screen"] = *screen;
    }
    return step;
}

} // namespace

Result<json> automationParams(const ParsedArgs& args) {
    json params;
    if (args.command == "observe") {
        return json{{"op", "observe"}};
    }
    if (args.command == "act") {
        if (int(args.has("file")) + int(args.has("actions")) + int(args.has("cancel")) != 1) {
            return invalid("Provide exactly one of --file, --actions or --cancel");
        }
        if (args.has("cancel")) {
            if (args.has("observe")) return invalid("--cancel does not take --observe");
            return json{{"op", "cancel"}};
        }
        auto actions = readActions(args);
        if (!actions) return std::move(actions).error();
        params = {{"op", "act"}, {"actions", std::move(actions).value()}};
    } else if (args.command == "input") {
        auto step = inputStep(args);
        if (!step) return std::move(step).error();
        params = {{"op", "act"}, {"actions", json::array({std::move(step).value()})}};
    } else {
        const auto& op = args.positionals.front();
        const bool page = op == "tree" || op == "find";
        const bool selector = args.has("path") || args.has("text");
        if ((op == "list" && (selector || args.has("screen"))) || (args.has("all") && op != "tree")) {
            return invalid("list takes no selectors; --all is only for tree");
        }
        if (!selector && (op == "find" || op == "inspect" || op == "click" || (op == "wait" && !args.has("screen")))) {
            return invalid("Specify --path or --text (or --screen for wait)");
        }
        json spec = json::object();
        for (auto key : {"screen", "path", "text"}) {
            if (auto value = args.value(key)) {
                if (value->empty()) return invalid(std::string("Empty --") + key);
                spec[key] = *value;
            }
        }
        for (std::string key : {"limit", "offset", "depth"}) {
            if (auto raw = args.value(key)) {
                if (!page) return invalid("--" + key + " requires tree or find");
                auto value = number(*raw, key == "limit" ? 1 : 0, key == "depth" ? 36 : key == "limit" ? 100 : 3000, key.c_str());
                if (!value) return value.error();
                spec[key] = value.value();
            }
        }
        if (op == "wait" || op == "click") {
            spec["type"] = op == "wait" ? "wait_ui" : "click";
            params = {{"op", "act"}, {"actions", json::array({spec})}};
        } else {
            if (args.has("observe")) return invalid("--observe requires an action");
            spec["op"] = op;
            spec["all"] = args.has("all");
            return spec;
        }
    }
    params["observe"] = args.has("observe");
    return params;
}

} // namespace nl::cli
