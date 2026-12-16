#pragma once

#include "netherlink/common/error.hpp"
#include "netherlink/common/file_tree.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace nl::host {

// `nlk sync` 的 PC 侧（design.md §10）：扫描 Mod 目录、与手机上的清单比对、给出要传的文件和该用的重载方式。

struct ModPack {
    std::string            type; // "behavior" | "resource"，取自 manifest.json 的 modules[].type
    std::string            name;   // 手机上的包名：manifest header.uuid 去掉横线（与 MCDevTool 相同），不同 Mod 的目录同名也不会冲突
    std::string            uuid;   // manifest header.uuid
    std::string            source; // 本地目录名，只用于显示
    std::filesystem::path  dir;
    std::vector<FileEntry> files; // 不含隐藏文件、__pycache__、*.pyc / *.pyo
};

// dir 本身是一个包（有 manifest.json），或者它的直接子目录是包（例如 MCDK 工程的 behavior_pack_x、resource_pack_x）。
// cache 非空时用它跳过大小与修改时间都没变的文件。
[[nodiscard]] Result<std::vector<ModPack>> scanModDir(const std::filesystem::path& dir, HashCache* cache = nullptr);

// 多个 Mod 目录（与 MCDevTool 的 included_mod_dirs 相同）：各自按 scanModDir 扫描后合并。
// 同一个目录给了两次只算一次；不同目录里出现同一个 uuid 的包时报错（否则一个会覆盖另一个）。
[[nodiscard]] Result<std::vector<ModPack>> scanModDirs(const std::vector<std::filesystem::path>& dirs, HashCache* cache = nullptr);

// 发给手机 sync.manifest 的参数，以及同步完成后 sync.commit 的参数（这个存档启用的包 = 这次同步的全部包）。
[[nodiscard]] nlohmann::json manifestRequest(const std::vector<ModPack>& packs, const std::string& world);
[[nodiscard]] nlohmann::json activePacks(const std::vector<ModPack>& packs, const std::string& world);

// 行为包内 .py 的相对路径 → 模块名（a/b.py → a.b，a/__init__.py → a）；不是 .py 时返回空。
[[nodiscard]] std::string pythonModuleName(std::string_view path);

struct PackChanges {
    std::string              type;
    std::string              name;
    std::string              source;
    bool                     added = false; // 手机上原来没有这个包
    std::vector<FileEntry>   upload;
    std::vector<std::string> remove;
};

struct SyncPlan {
    std::vector<PackChanges> packs;        // 每个本地包一项（没有变化的也列出）
    nlohmann::json           removedPacks = nlohmann::json::array(); // 这个存档原来启用、这次不再启用的包 [{type,name}]
    bool                     activeChanged = false; // 启用的包列表有变化
    std::uint64_t            uploadBytes   = 0;
    std::size_t              uploadFiles   = 0;
    std::size_t              removeFiles   = 0;
    // 自动判断的重载方式：none（没有变化）| python（只改了行为包里的 .py）| addons（其他变化，重进存档）
    std::string              reload = "none";
    std::vector<std::string> pythonModules;
};

// remote 是 sync.manifest 的结果。
[[nodiscard]] SyncPlan planSync(const std::vector<ModPack>& local, const nlohmann::json& remote);

[[nodiscard]] nlohmann::json toJson(const SyncPlan& plan);

} // namespace nl::host
