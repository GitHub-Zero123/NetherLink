#pragma once

#include "netherlink/common/error.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nl::host {

// MCDevTool 工程兼容：读 .mcdev.json（PC 上用 mcdk 开发 Mod 的工程配置），让 nlk sync / launch 与 mcdk run 用同一份配置。
// 只取在手机上有意义的部分（与 MCDevTool tools/mcdk/src/config.cpp 的键名、默认值一致）：
//   included_mod_dirs（字符串或 {path, enabled}；hot_reload 忽略，NetherLink 由 AI 显式同步）
//   world_folder_name → 存档 ID，world_name → 显示名，reset_world → 每次启动重建存档
//   world_seed、world_type（0 旧版有限 / 1 无限 / 2 超平坦）、game_mode（0 生存 / 1 创造 / 2 冒险）、
//   enable_cheats、keep_inventory、do_weather_cycle、do_daylight_cycle
// PC 专用的键（游戏路径、调试 Mod、热更新开关、日志协议、窗口、插件、MCP、调试器……）列入 ignored；
// 有意义但还不支持的设置（地图工程 world_source_path、experiment_options、auto_join_game=false）列入 unsupported。
struct McdevProject {
    std::filesystem::path              projectDir;
    std::filesystem::path              configFile;
    std::vector<std::filesystem::path> modDirs;      // 绝对路径，只含启用的
    std::string                        worldId;      // world_folder_name
    nlohmann::json                     worldSettings; // world.configure 的选项：name、seed?、type、game_mode、cheats、keep_inventory、weather_cycle、daylight_cycle
    bool                               resetWorld = false;
    std::vector<std::string>           ignored;
    std::vector<std::string>           unsupported;
    std::vector<std::string>           unknown;      // --set 里既不是已知键、也不在配置文件里的键（多半拼错了）

    [[nodiscard]] nlohmann::json toJson() const;
};

struct McdevProjectOptions {
    std::optional<std::filesystem::path> project;   // --project，默认当前目录
    std::optional<std::filesystem::path> config;    // --config，默认 <project>/.mcdev.json；相对路径相对当前目录
    std::vector<std::string>             overrides; // --set KEY=VALUE，按顺序应用
    std::filesystem::path                workingDirectory = std::filesystem::current_path();
};

// 有配置文件时返回工程。没有配置文件、也没有显式指定 --project / --config / --set 时返回 nullopt（不是工程目录）；
// 显式指定了却找不到配置，或配置有误时返回错误。
[[nodiscard]] Result<std::optional<McdevProject>> loadMcdevProject(const McdevProjectOptions& options);

// "a.b=value"：值能解析成 JSON 就按 JSON，否则按字符串；缺失的层级自动创建（与 mcdk --set 相同）。
[[nodiscard]] Result<void> applyConfigOverride(nlohmann::json& root, std::string_view expression);

} // namespace nl::host
