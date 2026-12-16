#include "netherlink/host/mcdev_project.hpp"

#include "netherlink/common/file_tree.hpp"

#include <algorithm>
#include <fstream>
#include <set>
#include <system_error>

namespace nl::host {

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;

// mcdk 认识、但在手机上没有意义的键
const std::set<std::string> kPcOnlyKeys{
    "game_executable_path", "include_debug_mod",  "pack_link_mode",           "log_protocol",
    "auto_hot_reload_mods", "auto_hot_reload_ui", "auto_hot_reload_shaders",  "auto_hot_reload_materials",
    "auto_hot_reload_particles", "debug_options", "modpc_debugger",           "ptvsd_debugger",
    "window_style",         "netease_config",     "mcp_server_config",        "plugins",
    "user_name",            "skin_info",
};
const std::set<std::string> kWorldKeys{
    "world_name",     "world_folder_name", "world_source_path", "reset_world",       "auto_join_game",
    "world_seed",     "world_type",        "game_mode",         "enable_cheats",     "keep_inventory",
    "do_weather_cycle", "do_daylight_cycle", "experiment_options",
};

bool isWorldId(const std::string& id) {
    if (id.empty() || id.size() > 64 || id.front() == '.') {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](const char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
}

Error configError(const fs::path& file, const std::string& message) {
    return makeError(ErrorCode::invalid_argument, pathToUtf8(file) + ": " + message);
}

// 取一个可选的键；类型不对时报错
template <class T>
Result<T> optionalValue(const json& root, const char* key, T fallback, const fs::path& file) {
    const auto found = root.find(key);
    if (found == root.end()) {
        return fallback;
    }
    if constexpr (std::is_same_v<T, bool>) {
        if (!found->is_boolean()) {
            return configError(file, std::string(key) + " must be true or false");
        }
    } else if constexpr (std::is_same_v<T, std::string>) {
        if (!found->is_string()) {
            return configError(file, std::string(key) + " must be a string");
        }
    } else {
        if (!found->is_number_integer()) {
            return configError(file, std::string(key) + " must be an integer");
        }
    }
    return found->get<T>();
}

} // namespace

json McdevProject::toJson() const {
    json dirs = json::array();
    for (const auto& dir : modDirs) {
        dirs.push_back(pathToUtf8(dir));
    }
    return json{{"project", pathToUtf8(projectDir)}, {"config", pathToUtf8(configFile)}, {"mod_dirs", std::move(dirs)},
                {"world", worldId},  {"world_settings", worldSettings}, {"reset_world", resetWorld},
                {"ignored", ignored}, {"unsupported", unsupported},      {"unknown", unknown}};
}

Result<void> applyConfigOverride(json& root, const std::string_view expression) {
    const auto separator = expression.find('=');
    if (separator == std::string_view::npos || separator == 0) {
        return makeError(ErrorCode::invalid_argument, "--set needs KEY=VALUE: " + std::string(expression));
    }
    const auto key  = expression.substr(0, separator);
    const auto text = std::string(expression.substr(separator + 1));
    json*       target = &root;
    std::size_t begin  = 0;
    while (true) {
        const auto dot  = key.find('.', begin);
        const auto part = std::string(key.substr(begin, dot == std::string_view::npos ? std::string_view::npos : dot - begin));
        if (part.empty()) {
            return makeError(ErrorCode::invalid_argument, "--set has an empty key segment: " + std::string(expression));
        }
        if (!target->is_object()) {
            *target = json::object();
        }
        if (dot == std::string_view::npos) {
            auto value          = json::parse(text, nullptr, false);
            (*target)[part]     = value.is_discarded() ? json(text) : std::move(value);
            return {};
        }
        target = &(*target)[part];
        begin  = dot + 1;
    }
}

Result<std::optional<McdevProject>> loadMcdevProject(const McdevProjectOptions& options) {
    std::error_code error;
    const auto      base       = options.workingDirectory;
    const auto      projectDir = fs::weakly_canonical(options.project ? base / *options.project : base, error);
    const auto      configFile = fs::weakly_canonical(options.config ? base / *options.config : projectDir / ".mcdev.json", error);
    const bool      explicitly = options.project || options.config || !options.overrides.empty();
    if (!fs::is_regular_file(configFile, error)) {
        if (!explicitly) {
            return std::optional<McdevProject>();
        }
        return makeError(ErrorCode::invalid_argument, "No MCDevTool config found at " + pathToUtf8(configFile),
                         "Pass --config <file>, or run from a directory with .mcdev.json");
    }

    std::ifstream in(configFile, std::ios::binary);
    auto          root = json::parse(in, nullptr, false, true); // 与 mcdk 相同：允许注释
    if (!root.is_object()) {
        return configError(configFile, "not a JSON object (or not valid JSON)");
    }
    const auto fileKeys = [&] {
        std::set<std::string> keys;
        for (const auto& [key, value] : root.items()) {
            keys.insert(key);
        }
        return keys;
    }();
    McdevProject project;
    project.projectDir = projectDir;
    project.configFile = configFile;
    for (const auto& expression : options.overrides) {
        if (auto applied = applyConfigOverride(root, expression); !applied) {
            return std::move(applied).error();
        }
        const auto top = expression.substr(0, std::min(expression.find('='), expression.find('.')));
        if (!kPcOnlyKeys.contains(top) && !kWorldKeys.contains(top) && top != "included_mod_dirs" && !fileKeys.contains(top)) {
            project.unknown.push_back(top);
        }
    }

    // ---- included_mod_dirs ----
    const auto dirs = root.contains("included_mod_dirs") ? root["included_mod_dirs"] : json::array({"./"});
    if (!dirs.is_array()) {
        return configError(configFile, "included_mod_dirs must be an array");
    }
    for (const auto& item : dirs) {
        std::string path;
        if (item.is_string()) {
            path = item.get<std::string>();
        } else if (item.is_object()) {
            if (item.contains("enabled") && !item["enabled"].is_boolean()) {
                return configError(configFile, "included_mod_dirs[].enabled must be true or false");
            }
            if (!item.value("enabled", true)) {
                continue;
            }
            const auto found = item.find("path");
            path = found != item.end() && found->is_string() ? found->get<std::string>() : std::string("./");
        } else {
            return configError(configFile, "included_mod_dirs entries must be paths or {\"path\": ...} objects");
        }
        const auto relative = pathFromUtf8(path);
        project.modDirs.push_back(fs::weakly_canonical(relative.is_absolute() ? relative : projectDir / relative, error));
    }

    // ---- 存档 ----
    auto folder = optionalValue<std::string>(root, "world_folder_name", "MC_DEV_WORLD", configFile);
    auto name   = optionalValue<std::string>(root, "world_name", "MC_DEV_WORLD", configFile);
    auto type   = optionalValue<int>(root, "world_type", 1, configFile);
    auto mode   = optionalValue<int>(root, "game_mode", 1, configFile);
    auto reset  = optionalValue<bool>(root, "reset_world", false, configFile);
    auto join   = optionalValue<bool>(root, "auto_join_game", true, configFile);
    for (auto* result : {&folder, &name}) {
        if (!*result) {
            return std::move(*result).error();
        }
    }
    for (auto* result : {&type, &mode}) {
        if (!*result) {
            return std::move(*result).error();
        }
    }
    for (auto* result : {&reset, &join}) {
        if (!*result) {
            return std::move(*result).error();
        }
    }
    if (!isWorldId(folder.value())) {
        return makeError(ErrorCode::invalid_argument,
                         pathToUtf8(configFile) + ": world_folder_name '" + folder.value()
                             + "' cannot be used as a world id on the phone (only letters, digits, '_', '-', '.')",
                         "Use --set world_folder_name=<ascii name>");
    }
    static const char* kTypes[] = {"old", "infinite", "flat"};
    static const char* kModes[] = {"survival", "creative", "adventure"};
    if (type.value() < 0 || type.value() > 2) {
        return configError(configFile, "world_type must be 0 (old), 1 (infinite) or 2 (flat)");
    }
    if (mode.value() < 0 || mode.value() > 2) {
        return configError(configFile, "game_mode must be 0 (survival), 1 (creative) or 2 (adventure)");
    }
    project.worldId       = folder.value();
    project.resetWorld    = reset.value();
    project.worldSettings = json{{"name", name.value()}, {"type", kTypes[type.value()]}, {"game_mode", kModes[mode.value()]}};
    for (const auto& [key, target] : {std::pair{"enable_cheats", "cheats"}, std::pair{"keep_inventory", "keep_inventory"},
                                      std::pair{"do_weather_cycle", "weather_cycle"}, std::pair{"do_daylight_cycle", "daylight_cycle"}}) {
        auto value = optionalValue<bool>(root, key, true, configFile);
        if (!value) {
            return std::move(value).error();
        }
        project.worldSettings[target] = value.value();
    }
    if (const auto seed = root.find("world_seed"); seed != root.end() && !seed->is_null()) {
        if (seed->is_number_integer()) {
            project.worldSettings["seed"] = std::to_string(seed->get<std::int64_t>());
        } else if (seed->is_string() && !seed->get<std::string>().empty()) {
            project.worldSettings["seed"] = seed->get<std::string>();
        } else {
            return configError(configFile, "world_seed must be an integer or null");
        }
    }

    // ---- 不支持与忽略的设置 ----
    const auto source = root.find("world_source_path");
    if (source == root.end() || (source->is_string() && source->get<std::string>() == "auto")) {
        if (fs::is_regular_file(projectDir / "level.dat", error)) {
            project.unsupported.push_back("world_source_path (map project: the world itself is not copied to the phone)");
        }
    } else if (source->is_string() && !source->get<std::string>().empty()) {
        project.unsupported.push_back("world_source_path (map project: the world itself is not copied to the phone)");
    }
    if (const auto experiments = root.find("experiment_options"); experiments != root.end() && experiments->is_object()) {
        for (const auto& [key, value] : experiments->items()) {
            if (value.is_boolean() && value.get<bool>()) {
                project.unsupported.push_back("experiment_options." + key);
            }
        }
    }
    if (!join.value()) {
        project.unsupported.push_back("auto_join_game=false (nlk launch always enters the world)");
    }
    for (const auto& key : fileKeys) {
        if (kPcOnlyKeys.contains(key)) {
            project.ignored.push_back(key);
        }
    }
    return std::optional<McdevProject>(std::move(project));
}

} // namespace nl::host
