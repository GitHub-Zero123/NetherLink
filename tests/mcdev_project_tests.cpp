// MCDevTool 工程兼容：.mcdev.json 的读取（host::loadMcdevProject）。键名与默认值对照 MCDevTool tools/mcdk/src/config.cpp。

#include "netherlink/common/file_tree.hpp"
#include "netherlink/host/mcdev_project.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;
using nl::host::McdevProjectOptions;

struct Fixture {
    fs::path root;
    Fixture() {
        root = fs::temp_directory_path() / ("nl-mcdev-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root / "proj" / "mods");
    }
    ~Fixture() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    fs::path project() const { return root / "proj"; }
    void     write(const std::string& text, const fs::path& file = {}) const {
        std::ofstream(file.empty() ? project() / ".mcdev.json" : file, std::ios::binary) << text;
    }
    McdevProjectOptions options() const {
        McdevProjectOptions options;
        options.workingDirectory = project();
        return options;
    }
};

bool contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find_if(list.begin(), list.end(), [&](const std::string& item) { return item.starts_with(value); }) != list.end();
}

void notAProject() {
    Fixture fixture;
    auto    result = nl::host::loadMcdevProject(fixture.options());
    CHECK(result.ok() && !result.value().has_value()); // 没有 .mcdev.json：不是工程，沿用原来的行为

    auto explicitConfig   = fixture.options();
    explicitConfig.config = "missing.json";
    CHECK(!nl::host::loadMcdevProject(explicitConfig).ok()); // 显式指定却找不到：报错
    auto withSet      = fixture.options();
    withSet.overrides = {"reset_world=true"};
    CHECK(!nl::host::loadMcdevProject(withSet).ok());
}

void mcdkDefaults() {
    Fixture fixture;
    fixture.write("{}");
    auto result = nl::host::loadMcdevProject(fixture.options());
    CHECK(result.ok() && result.value().has_value());
    const auto& project = *result.value();
    CHECK(project.modDirs.size() == 1 && project.modDirs[0] == fs::weakly_canonical(fixture.project())); // 默认 ["./"]
    CHECK(project.worldId == "MC_DEV_WORLD");
    CHECK(project.worldSettings["name"] == "MC_DEV_WORLD");
    CHECK(project.worldSettings["type"] == "infinite");  // mcdk 默认 world_type 1
    CHECK(project.worldSettings["game_mode"] == "creative");
    CHECK(project.worldSettings["cheats"] == true && project.worldSettings["keep_inventory"] == true);
    CHECK(project.worldSettings["weather_cycle"] == true && project.worldSettings["daylight_cycle"] == true);
    CHECK(!project.worldSettings.contains("seed")); // world_seed 为空：随机
    CHECK(!project.resetWorld);
    CHECK(project.ignored.empty() && project.unsupported.empty() && project.unknown.empty());
}

void fullConfig() {
    Fixture fixture;
    fs::create_directories(fixture.root / "shared");
    fixture.write(R"({
        // 首次运行将会自动生成 .mcdev.json 文件（mcdk 生成的文件带注释）
        "included_mod_dirs": ["./mods", {"path": "../shared", "hot_reload": false}, {"path": "./off", "enabled": false}],
        "game_executable_path": "D:/MCStudio/Minecraft.Windows.exe",
        "world_seed": 12345,
        "reset_world": true,
        "world_name": "冒烟测试",
        "world_folder_name": "smoke_world",
        "world_type": 2,
        "game_mode": 0,
        "enable_cheats": false,
        "keep_inventory": false,
        "do_weather_cycle": false,
        "do_daylight_cycle": true,
        "include_debug_mod": true,
        "auto_hot_reload_mods": true,
        "log_protocol": 0,
        "experiment_options": {"gametest": true, "data_driven_biomes": false},
        "plugins": []
    })");
    auto result = nl::host::loadMcdevProject(fixture.options());
    CHECK(result.ok() && result.value().has_value());
    const auto& project = *result.value();
    CHECK(project.modDirs.size() == 2); // enabled=false 的不算
    CHECK(project.modDirs[0] == fs::weakly_canonical(fixture.project() / "mods"));
    CHECK(project.modDirs[1] == fs::weakly_canonical(fixture.root / "shared")); // 相对路径以工程目录为基准
    CHECK(project.worldId == "smoke_world");
    CHECK(project.worldSettings["name"] == "冒烟测试");
    CHECK(project.worldSettings["type"] == "flat" && project.worldSettings["game_mode"] == "survival");
    CHECK(project.worldSettings["seed"] == "12345");
    CHECK(project.worldSettings["cheats"] == false && project.worldSettings["keep_inventory"] == false);
    CHECK(project.worldSettings["weather_cycle"] == false && project.worldSettings["daylight_cycle"] == true);
    CHECK(project.resetWorld);
    CHECK(contains(project.ignored, "game_executable_path") && contains(project.ignored, "include_debug_mod")
          && contains(project.ignored, "plugins") && contains(project.ignored, "log_protocol"));
    CHECK(contains(project.unsupported, "experiment_options.gametest"));
    CHECK(!contains(project.unsupported, "experiment_options.data_driven_biomes"));
    const auto json = project.toJson();
    CHECK(json["world"] == "smoke_world" && json["mod_dirs"].size() == 2);
}

void overrides() {
    Fixture fixture;
    fixture.write(R"({"world_folder_name": "a", "netease_config": {"chat_extension": false}})");
    auto options      = fixture.options();
    options.overrides = {"world_folder_name=b", "reset_world=true", "world_seed=42", "included_mod_dirs=[\"./mods\"]",
                         "netease_config.chat_extension=true", "wrold_name=typo"};
    auto result = nl::host::loadMcdevProject(options);
    CHECK(result.ok() && result.value().has_value());
    const auto& project = *result.value();
    CHECK(project.worldId == "b");
    CHECK(project.resetWorld);
    CHECK(project.worldSettings["seed"] == "42");
    CHECK(project.modDirs.size() == 1 && project.modDirs[0] == fs::weakly_canonical(fixture.project() / "mods"));
    CHECK(contains(project.unknown, "wrold_name")); // 拼错的键
    CHECK(!contains(project.unknown, "netease_config"));

    // 值按 JSON 解析：123 是数字，world_name 要字符串时写成 JSON 字符串（与 mcdk 相同）
    auto number      = fixture.options();
    number.overrides = {"world_name=123"};
    CHECK(!nl::host::loadMcdevProject(number).ok());
    auto text      = fixture.options();
    text.overrides = {"world_name=\"123\""};
    auto named     = nl::host::loadMcdevProject(text);
    CHECK(named.ok() && named.value()->worldSettings["name"] == "123");

    json root = json::object();
    CHECK(nl::host::applyConfigOverride(root, "a.b.c=1").ok());
    CHECK(root["a"]["b"]["c"] == 1);
    CHECK(nl::host::applyConfigOverride(root, "name=hello world").ok());
    CHECK(root["name"] == "hello world");
    CHECK(nl::host::applyConfigOverride(root, "quoted=\"123\"").ok());
    CHECK(root["quoted"] == "123");
    CHECK(!nl::host::applyConfigOverride(root, "novalue").ok());
    CHECK(!nl::host::applyConfigOverride(root, "=1").ok());
    CHECK(!nl::host::applyConfigOverride(root, "a..b=1").ok());
}

void explicitProjectAndConfig() {
    Fixture fixture;
    fixture.write(R"({"world_folder_name": "from_other"})", fixture.root / "other.json");
    auto options    = McdevProjectOptions{};
    options.workingDirectory = fixture.root;
    options.project = "proj";
    options.config  = "other.json"; // 相对调用者所在目录；相对路径仍以工程目录为基准
    auto result     = nl::host::loadMcdevProject(options);
    CHECK(result.ok() && result.value().has_value());
    CHECK(result.value()->worldId == "from_other");
    CHECK(result.value()->modDirs[0] == fs::weakly_canonical(fixture.project()));
}

void badConfigs() {
    Fixture fixture;
    for (const auto* text : {R"([])", R"({"included_mod_dirs": "./"})", R"({"included_mod_dirs": [1]})", R"({"world_type": 5})",
                             R"({"game_mode": "creative"})", R"({"enable_cheats": "yes"})", R"({"world_folder_name": "中文存档"})",
                             R"({"world_seed": true})", R"({not json)"}) {
        fixture.write(text);
        CHECK(!nl::host::loadMcdevProject(fixture.options()).ok());
    }
}

void mapProjects() {
    Fixture fixture;
    fixture.write("{}");
    std::ofstream(fixture.project() / "level.dat", std::ios::binary) << "x";
    auto result = nl::host::loadMcdevProject(fixture.options());
    CHECK(result.ok() && contains(result.value()->unsupported, "world_source_path")); // 地图工程：提示不支持
    fixture.write(R"({"world_source_path": null, "auto_join_game": false})");
    result = nl::host::loadMcdevProject(fixture.options());
    CHECK(result.ok() && !contains(result.value()->unsupported, "world_source_path"));
    CHECK(contains(result.value()->unsupported, "auto_join_game"));
}

} // namespace

int main() {
    notAProject();
    mcdkDefaults();
    fullConfig();
    overrides();
    explicitProjectAndConfig();
    badConfigs();
    mapProjects();
    return nl::test::finish("mcdev_project_tests");
}
