#include "netherlink/host/mod_sync.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <system_error>

namespace nl::host {

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;

bool skipEntry(std::string_view, const std::string_view name, const bool directory) {
    if (name.starts_with('.')) {
        return true; // .git、.idea、.DS_Store 等
    }
    if (directory) {
        return name == "__pycache__";
    }
    return name.ends_with(".pyc") || name.ends_with(".pyo");
}

Result<std::string> packType(const fs::path& manifest) {
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        return makeError(ErrorCode::invalid_argument, "Cannot read " + pathToUtf8(manifest));
    }
    const auto document = json::parse(in, nullptr, false, true); // 网易的 manifest 有时带注释
    if (!document.is_object() || !document.contains("modules") || !document["modules"].is_array()) {
        return makeError(ErrorCode::invalid_argument, pathToUtf8(manifest) + " is not a pack manifest (no modules array)");
    }
    for (const auto& module : document["modules"]) {
        if (module.is_object() && module.value("type", "") == "resources") {
            return std::string("resource");
        }
    }
    return std::string("behavior");
}

Result<ModPack> scanPack(const fs::path& dir) {
    auto type = packType(dir / "manifest.json");
    if (!type) {
        return std::move(type).error();
    }
    ModPack pack;
    pack.type = std::move(type).value();
    pack.name = pathToUtf8(dir.filename());
    pack.dir  = dir;
    if (!isSafeName(pack.name)) {
        return makeError(ErrorCode::invalid_argument, "Unsupported pack directory name: " + pack.name);
    }
    auto files = scanFileTree(dir, skipEntry);
    if (!files) {
        return std::move(files).error();
    }
    pack.files = std::move(files).value();
    return pack;
}

std::string key(const std::string& type, const std::string& name) {
    return type + "/" + name;
}

} // namespace

Result<std::vector<ModPack>> scanModDir(const fs::path& input) {
    std::error_code error;
    const auto      dir = fs::weakly_canonical(input, error);
    if (error || !fs::is_directory(dir, error)) {
        return makeError(ErrorCode::invalid_argument, "Not a directory: " + pathToUtf8(input));
    }
    std::vector<ModPack> packs;
    if (fs::is_regular_file(dir / "manifest.json", error)) {
        auto pack = scanPack(dir);
        if (!pack) {
            return std::move(pack).error();
        }
        packs.push_back(std::move(pack).value());
        return packs;
    }
    std::vector<fs::path> children;
    for (const auto& entry : fs::directory_iterator(dir, error)) {
        if (entry.is_directory(error) && fs::is_regular_file(entry.path() / "manifest.json", error)
            && !skipEntry({}, pathToUtf8(entry.path().filename()), true)) {
            children.push_back(entry.path());
        }
    }
    std::sort(children.begin(), children.end());
    std::set<std::string> seen;
    for (const auto& child : children) {
        auto pack = scanPack(child);
        if (!pack) {
            return std::move(pack).error();
        }
        if (!seen.insert(key(pack.value().type, pack.value().name)).second) {
            return makeError(ErrorCode::invalid_argument, "Two packs are named " + pack.value().name);
        }
        packs.push_back(std::move(pack).value());
    }
    if (packs.empty()) {
        return makeError(ErrorCode::invalid_argument,
                         "No pack found in " + pathToUtf8(dir),
                         "Point nlk sync at a pack directory (with manifest.json) or at a directory whose subdirectories are packs");
    }
    return packs;
}

json manifestRequest(const std::vector<ModPack>& packs) {
    json list = json::array();
    for (const auto& pack : packs) {
        list.push_back({{"type", pack.type}, {"name", pack.name}});
    }
    return json{{"packs", std::move(list)}};
}

json activePacks(const std::vector<ModPack>& packs) {
    json active{{"behavior_packs", json::array()}, {"resource_packs", json::array()}};
    for (const auto& pack : packs) {
        active[pack.type == "resource" ? "resource_packs" : "behavior_packs"].push_back(pack.name);
    }
    return active;
}

std::string pythonModuleName(std::string_view path) {
    if (!path.ends_with(".py")) {
        return {};
    }
    path.remove_suffix(3);
    if (path == "__init__") {
        return {};
    }
    if (path.ends_with("/__init__")) {
        path.remove_suffix(9);
    }
    std::string name(path);
    std::replace(name.begin(), name.end(), '/', '.');
    return name;
}

SyncPlan planSync(const std::vector<ModPack>& local, const json& remote) {
    std::map<std::string, std::map<std::string, std::string>> remoteFiles; // 包 → 路径 → 指纹
    std::set<std::string>                                     remoteExists;
    for (const auto& pack : remote.value("packs", json::array())) {
        const auto id = key(pack.value("type", ""), pack.value("name", ""));
        if (pack.value("exists", false)) {
            remoteExists.insert(id);
        }
        auto& files = remoteFiles[id];
        for (const auto& file : pack.value("files", json::array())) {
            files[file.value("path", "")] = file.value("hash", "") + "/" + std::to_string(file.value("size", std::uint64_t{0}));
        }
    }

    SyncPlan plan;
    bool     onlyPython = true;
    for (const auto& pack : local) {
        PackChanges changes;
        changes.type  = pack.type;
        changes.name  = pack.name;
        const auto id = key(pack.type, pack.name);
        changes.added = !remoteExists.contains(id);
        auto device   = remoteFiles[id];
        for (const auto& file : pack.files) {
            const auto found = device.find(file.path);
            if (found == device.end() || found->second != file.hash + "/" + std::to_string(file.size)) {
                changes.upload.push_back(file);
                plan.uploadBytes += file.size;
                const auto module = pack.type == "behavior" ? pythonModuleName(file.path) : std::string();
                if (module.empty()) {
                    onlyPython = false;
                } else {
                    plan.pythonModules.push_back(module);
                }
            }
            if (found != device.end()) {
                device.erase(found);
            }
        }
        for (const auto& [path, unused] : device) { // 手机上有、本地已经没有的文件
            changes.remove.push_back(path);
        }
        plan.uploadFiles += changes.upload.size();
        plan.removeFiles += changes.remove.size();
        if (changes.added || !changes.remove.empty()) {
            onlyPython = false;
        }
        plan.packs.push_back(std::move(changes));
    }

    // 启用列表：手机上记录的 vs 这次同步的
    const auto wanted = activePacks(local);
    const auto active = remote.value("active", json::object());
    for (const auto& [listKey, type] : {std::pair{"behavior_packs", "behavior"}, std::pair{"resource_packs", "resource"}}) {
        const auto            now = wanted.at(listKey);
        std::set<std::string> want(now.begin(), now.end());
        std::set<std::string> have;
        for (const auto& name : active.value(listKey, json::array())) {
            if (name.is_string()) {
                have.insert(name.get<std::string>());
            }
        }
        if (want != have) {
            plan.activeChanged = true;
        }
        for (const auto& name : have) {
            if (!want.contains(name)) {
                plan.removedPacks.push_back({{"type", type}, {"name", name}});
            }
        }
    }

    if (plan.uploadFiles == 0 && plan.removeFiles == 0 && !plan.activeChanged) {
        plan.reload = "none";
        plan.pythonModules.clear();
    } else if (onlyPython && !plan.activeChanged) {
        plan.reload = "python";
    } else {
        plan.reload = "addons";
        plan.pythonModules.clear();
    }
    return plan;
}

json toJson(const SyncPlan& plan) {
    json packs = json::array();
    for (const auto& pack : plan.packs) {
        json upload = json::array();
        for (const auto& file : pack.upload) {
            upload.push_back(file.path);
        }
        packs.push_back({{"type", pack.type}, {"name", pack.name}, {"added", pack.added}, {"upload", std::move(upload)}, {"remove", pack.remove}});
    }
    return json{
        {"packs", std::move(packs)},
        {"removed_packs", plan.removedPacks},
        {"upload_files", plan.uploadFiles},
        {"upload_bytes", plan.uploadBytes},
        {"remove_files", plan.removeFiles},
        {"reload", plan.reload},
        {"python_modules", plan.pythonModules},
    };
}

} // namespace nl::host
