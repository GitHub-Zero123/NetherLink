#include "netherlink/host/mod_sync.hpp"

#include <algorithm>
#include <cctype>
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

bool isUuid(const std::string& text) {
    if (text.size() != 36) {
        return false;
    }
    for (std::size_t index = 0; index < text.size(); ++index) {
        const char c = text[index];
        if (index == 8 || index == 13 || index == 18 || index == 23) {
            if (c != '-') {
                return false;
            }
        } else if (!std::isxdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return true;
}

// manifest.json → 包类型与 uuid
Result<std::pair<std::string, std::string>> readManifest(const fs::path& manifest) {
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        return makeError(ErrorCode::invalid_argument, "Cannot read " + pathToUtf8(manifest));
    }
    const auto document = json::parse(in, nullptr, false, true); // 网易的 manifest 有时带注释
    if (!document.is_object() || !document.contains("modules") || !document["modules"].is_array()) {
        return makeError(ErrorCode::invalid_argument, pathToUtf8(manifest) + " is not a pack manifest (no modules array)");
    }
    const auto header = document.value("header", json::object());
    const auto uuid   = header.is_object() && header.contains("uuid") && header["uuid"].is_string() ? header["uuid"].get<std::string>() : std::string();
    if (!isUuid(uuid)) {
        return makeError(ErrorCode::invalid_argument, pathToUtf8(manifest) + " has no valid header.uuid");
    }
    std::string type = "behavior";
    for (const auto& module : document["modules"]) {
        if (module.is_object() && module.value("type", "") == "resources") {
            type = "resource";
        }
    }
    return std::pair{type, uuid};
}

Result<ModPack> scanPack(const fs::path& dir, HashCache* cache) {
    auto manifest = readManifest(dir / "manifest.json");
    if (!manifest) {
        return std::move(manifest).error();
    }
    ModPack pack;
    pack.type   = manifest.value().first;
    pack.uuid   = manifest.value().second;
    pack.name   = pack.uuid;
    std::erase(pack.name, '-');
    std::transform(pack.name.begin(), pack.name.end(), pack.name.begin(), [](const char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
    pack.source = pathToUtf8(dir.filename());
    pack.dir    = dir;
    auto files = scanFileTree(dir, skipEntry, cache);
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

Result<std::vector<ModPack>> scanModDir(const fs::path& input, HashCache* cache) {
    std::error_code error;
    const auto      dir = fs::weakly_canonical(input, error);
    if (error || !fs::is_directory(dir, error)) {
        return makeError(ErrorCode::invalid_argument, "Not a directory: " + pathToUtf8(input));
    }
    std::vector<ModPack> packs;
    if (fs::is_regular_file(dir / "manifest.json", error)) {
        auto pack = scanPack(dir, cache);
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
        auto pack = scanPack(child, cache);
        if (!pack) {
            return std::move(pack).error();
        }
        if (!seen.insert(key(pack.value().type, pack.value().name)).second) {
            return makeError(ErrorCode::invalid_argument, "Two packs share the uuid " + pack.value().uuid + " (" + pack.value().source + ")");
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

Result<std::vector<ModPack>> scanModDirs(const std::vector<fs::path>& dirs, HashCache* cache) {
    if (dirs.empty()) {
        return makeError(ErrorCode::invalid_argument, "No mod directory given");
    }
    std::vector<ModPack>                   packs;
    std::set<std::string>                  seenDirs;
    std::map<std::string, std::string>     owners; // type/name → 来源（目录/包目录名）
    for (const auto& input : dirs) {
        std::error_code error;
        const auto      dir = pathToUtf8(fs::weakly_canonical(input, error));
        if (!seenDirs.insert(dir).second) {
            continue;
        }
        auto scanned = scanModDir(input, cache);
        if (!scanned) {
            return std::move(scanned).error();
        }
        for (auto& pack : scanned.value()) {
            const auto id     = key(pack.type, pack.name);
            const auto source = pathToUtf8(pack.dir);
            if (const auto found = owners.find(id); found != owners.end()) {
                return makeError(ErrorCode::invalid_argument,
                                 "Two packs share the uuid " + pack.uuid + ": " + found->second + " and " + source,
                                 "Each pack needs its own header.uuid in manifest.json");
            }
            owners.emplace(id, source);
            packs.push_back(std::move(pack));
        }
    }
    return packs;
}

json manifestRequest(const std::vector<ModPack>& packs, const std::string& world, const std::size_t pageBytes) {
    json list = json::array();
    for (const auto& pack : packs) {
        list.push_back({{"type", pack.type}, {"name", pack.name}});
    }
    json request{{"world", world}, {"packs", std::move(list)}};
    if (pageBytes > 0) {
        request["page_bytes"] = pageBytes;
    }
    return request;
}

Result<bool> mergeManifestPage(json& merged, json page, json& request) {
    if (!page.is_object()) {
        return makeError(ErrorCode::protocol_error, "sync.manifest returned no object");
    }
    auto next = page.contains("next") ? std::move(page["next"]) : json();
    page.erase("next");
    if (!merged.is_object()) {
        merged = std::move(page);
    } else {
        auto& packs = merged["packs"];
        for (auto& pack : page.value("packs", json::array())) {
            const auto id    = key(pack.value("type", ""), pack.value("name", ""));
            const auto found = std::find_if(packs.begin(), packs.end(), [&](const json& item) {
                return key(item.value("type", ""), item.value("name", "")) == id;
            });
            if (found == packs.end()) {
                packs.push_back(std::move(pack));
                continue;
            }
            (*found)["exists"] = found->value("exists", false) || pack.value("exists", false);
            auto& files        = (*found)["files"];
            for (auto& file : pack.value("files", json::array())) {
                files.push_back(std::move(file));
            }
        }
        merged["active"] = page.value("active", json::object()); // 以最后一页为准
        merged["cache"]  = page.value("cache", json::object());  // agent 的计数是累计值
    }
    if (next.is_null()) {
        request.erase("cursor");
        return false;
    }
    if (request.contains("cursor") && request["cursor"] == next) {
        return makeError(ErrorCode::protocol_error, "sync.manifest returned the same page twice");
    }
    request["cursor"] = std::move(next);
    return true;
}

json activePacks(const std::vector<ModPack>& packs, const std::string& world) {
    json active{{"world", world}, {"behavior_packs", json::array()}, {"resource_packs", json::array()}};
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
        changes.type   = pack.type;
        changes.name   = pack.name;
        changes.source = pack.source;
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
    const auto wanted = activePacks(local, {});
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
        packs.push_back({{"type", pack.type}, {"name", pack.name}, {"source", pack.source}, {"added", pack.added},
                         {"upload", std::move(upload)}, {"remove", pack.remove}});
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
