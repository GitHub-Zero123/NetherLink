#include "netherlink/agent/mod_store.hpp"

#include "netherlink/common/bytes.hpp"
#include "netherlink/common/file_tree.hpp"
#include "netherlink/proto/mux_frame.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <system_error>

#include <zstd.h>

namespace nl::agent {

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;

constexpr std::string_view kPartSuffix = ".nlpart"; // 正在接收的文件，校验通过后改名为正式文件名
// sync.manifest 一页里文件条目的上限：回复只能作为一个 mux 帧发出（最多 1 MiB），留出包信息与启用列表的余量
constexpr std::size_t kMaxManifestPageBytes = proto::kMaxMuxPayload / 2;

bool isWorldId(const std::string_view id) {
    if (id.empty() || id.size() > 64 || id.front() == '.') {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](const char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
}

json readJsonFile(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return in ? json::parse(in, nullptr, false) : json();
}

Result<void> writeJsonFile(const fs::path& file, const json& value) {
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    auto temp = file;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << value.dump(2);
        if (!out) {
            return makeError(ErrorCode::internal_error, "Cannot write " + pathToUtf8(temp));
        }
    }
    fs::rename(temp, file, error);
    if (error) {
        return makeError(ErrorCode::internal_error, "Cannot replace " + pathToUtf8(file) + ": " + error.message());
    }
    return {};
}

std::string readText(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// 存档目录占用的字节数与最近一次写入时间（毫秒时间戳）：用来判断哪些存档已经没人玩了。
void measureWorld(const fs::path& dir, std::uintmax_t& bytes, std::int64_t& lastPlayed) {
    std::error_code error;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, error), end;
         !error && it != end; it.increment(error)) {
        std::error_code entryError;
        if (!it->is_regular_file(entryError)) {
            continue;
        }
        if (const auto size = it->file_size(entryError); !entryError) {
            bytes += size;
        }
        if (const auto written = it->last_write_time(entryError); !entryError) {
            // libc++ 上没有 file_clock::to_sys：按两个时钟的当前时刻换算
            const auto age = fs::file_time_type::clock::now() - written;
            const auto at  = std::chrono::system_clock::now() - std::chrono::duration_cast<std::chrono::system_clock::duration>(age);
            const auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(at.time_since_epoch()).count();
            lastPlayed     = std::max(lastPlayed, static_cast<std::int64_t>(ms));
        }
    }
}

std::string randomSeed() {
    std::random_device                      device;
    std::uniform_int_distribution<long long> digits(1, 2147483647LL);
    return std::to_string(digits(device));
}

// 存档配置里的选项：名称 → 允许的取值（字符串选项）或布尔
const std::vector<std::pair<const char*, std::vector<const char*>>> kChoiceOptions{
    {"type", {"flat", "infinite", "old"}},
    {"game_mode", {"creative", "survival", "adventure"}},
    {"difficulty", {"peaceful", "easy", "normal", "hard"}},
};
const std::vector<const char*> kBoolOptions{"cheats", "keep_inventory", "daylight_cycle", "weather_cycle", "mob_spawn"};

json defaultWorld(const std::string& id) {
    return json{
        {"id", id},
        {"name", id == kDefaultWorldId ? std::string(kDefaultWorldName) : id},
        {"seed", id == kDefaultWorldId ? std::string("20261216") : randomSeed()},
        {"type", "flat"},
        {"game_mode", "creative"},
        {"difficulty", "peaceful"},
        {"cheats", true},
        {"keep_inventory", true},
        {"daylight_cycle", true},
        {"weather_cycle", true},
        {"mob_spawn", true},
        {"behavior_packs", json::array()},
        {"resource_packs", json::array()},
    };
}

class Store {
public:
    explicit Store(StoreOptions options) : options_(std::move(options)) {}

    // ---- sync ----------------------------------------------------------------

    // 分页（可选）：请求带 page_bytes 时，一页只放约这么多字节的文件条目（至少一条），还有剩余时结果带 next，
    // 下一页把它原样作为 cursor 发回。不带 page_bytes 时一次返回全部（旧版 nlk 的用法）。
    // 第一页扫描全部包并记下结果，后面的页从记下的结果里取，不再重新扫描；
    // 记录丢失时（例如 agent 重启）按 cursor 重新扫描。
    Result<json> manifest(const json& params) {
        auto world = worldParam(params);
        if (!world) {
            return std::move(world).error();
        }
        const auto requested = params.value("page_bytes", std::uint64_t{0});
        const auto pageBytes = static_cast<std::size_t>(std::min<std::uint64_t>(requested, kMaxManifestPageBytes));
        const auto cursor    = params.value("cursor", json::object());
        const auto first     = cursor.value("pack", std::size_t{0});
        const auto after     = cursor.value("after", std::string());
        const auto requests  = params.value("packs", json::array());
        const auto key       = world.value() + '\n' + requests.dump();
        if (!params.contains("cursor") || !manifestScan_ || manifestScan_->key != key) {
            loadCache();
            ManifestScan scan{key, {}};
            for (const auto& pack : requests) {
                auto dir = packDir(pack);
                if (!dir) {
                    return std::move(dir).error();
                }
                std::error_code error;
                const bool      exists = fs::is_directory(dir.value(), error);
                auto files = scanFileTree(dir.value(), [](std::string_view, const std::string_view name, const bool directory) {
                    return !directory && name.ends_with(kPartSuffix);
                }, &cache_);
                if (!files) {
                    return std::move(files).error();
                }
                scan.packs.push_back({exists, std::move(files).value()});
            }
            (void)cache_.save(cacheFile());
            manifestScan_ = std::move(scan);
        }

        json        packs = json::array();
        json        next;
        std::size_t used = 0;
        for (std::size_t index = first; index < requests.size() && next.is_null(); ++index) {
            const auto& [exists, files] = manifestScan_->packs[index];
            json list = json::array();
            for (const auto& file : files) {
                if (index == first && !after.empty() && file.path <= after) {
                    continue; // 上一页已经给过（文件按路径排序）
                }
                json       entry{{"path", file.path}, {"size", file.size}, {"hash", file.hash}};
                const auto size = entry.dump().size() + 1;
                if (pageBytes > 0 && used > 0 && used + size > pageBytes) {
                    next = {{"pack", index}, {"after", list.empty() ? std::string() : list.back().value("path", "")}};
                    break;
                }
                used += size;
                list.push_back(std::move(entry));
            }
            if (next.is_null() || !list.empty()) {
                const auto& pack = requests[index];
                packs.push_back({{"type", pack.value("type", "")}, {"name", pack.value("name", "")}, {"exists", exists}, {"files", std::move(list)}});
            }
        }
        if (next.is_null()) {
            manifestScan_.reset(); // 最后一页
        }
        const auto config = readWorld(world.value());
        json result{
            {"packs", std::move(packs)},
            {"active", {{"behavior_packs", config.value("behavior_packs", json::array())}, {"resource_packs", config.value("resource_packs", json::array())}}},
            {"cache", {{"hits", cache_.hits()}, {"misses", cache_.misses()}}},
        };
        if (!next.is_null()) {
            result["next"] = std::move(next);
        }
        return result;
    }

    Result<json> remove(const json& params) {
        auto dir = packDir(params);
        if (!dir) {
            return std::move(dir).error();
        }
        loadCache();
        json deleted = json::array();
        for (const auto& item : params.value("paths", json::array())) {
            const auto path = item.is_string() ? item.get<std::string>() : std::string();
            if (!isSafeRelativePath(path)) {
                return makeError(ErrorCode::invalid_argument, "path must be a relative path inside the pack: " + path);
            }
            std::error_code error;
            auto            file = joinRelative(dir.value(), path);
            if (fs::remove(file, error)) {
                deleted.push_back(path);
            }
            cache_.erase(file);
            // 删掉因此变空的目录，直到包目录为止
            for (auto parent = file.parent_path(); parent != dir.value() && fs::is_empty(parent, error) && !error;
                 parent      = parent.parent_path()) {
                fs::remove(parent, error);
            }
        }
        return json{{"deleted", std::move(deleted)}};
    }

    Result<json> commit(const json& params) {
        auto world = worldParam(params);
        if (!world) {
            return std::move(world).error();
        }
        json lists = json::object();
        for (const auto* key : {"behavior_packs", "resource_packs"}) {
            json names = json::array();
            for (const auto& name : params.value(key, json::array())) {
                if (!name.is_string() || !isSafeName(name.get<std::string>())) {
                    return makeError(ErrorCode::invalid_argument, std::string(key) + " must be a list of pack names");
                }
                names.push_back(name);
            }
            lists[key] = std::move(names);
        }
        // 登记同步过的包，再把这个存档启用的包换成这次的列表
        auto managed = readManaged();
        for (const auto& [key, type] : {std::pair{"behavior_packs", "behavior"}, std::pair{"resource_packs", "resource"}}) {
            for (const auto& name : lists[key]) {
                managed.insert({type, name.get<std::string>()});
            }
        }
        if (auto saved = writeManaged(managed); !saved) {
            return std::move(saved).error();
        }
        auto config              = readWorld(world.value());
        config["behavior_packs"] = lists["behavior_packs"];
        config["resource_packs"] = lists["resource_packs"];
        if (auto saved = writeJsonFile(worldConfigFile(world.value()), config); !saved) {
            return std::move(saved).error();
        }
        auto removed = collectPacks();
        (void)cache_.save(cacheFile());
        return json{{"world", world.value()}, {"active", std::move(lists)}, {"removed", std::move(removed)}};
    }

    // ---- worlds --------------------------------------------------------------

    Result<json> listWorlds(const json&) {
        std::set<std::string> ids;
        std::error_code       error;
        for (const auto& entry : fs::directory_iterator(worldsDir(), error)) {
            const auto name = pathToUtf8(entry.path().filename());
            if (name.ends_with(".json") && isWorldId(name.substr(0, name.size() - 5))) {
                ids.insert(name.substr(0, name.size() - 5));
            }
        }
        for (const auto& root : options_.worldRoots) {
            for (const auto& entry : fs::directory_iterator(root / "minecraftWorlds", error)) {
                const auto name = pathToUtf8(entry.path().filename());
                if (entry.is_directory(error) && isWorldId(name)) {
                    ids.insert(name);
                }
            }
            error.clear();
        }
        ids.insert(kDefaultWorldId);
        const auto game   = currentGame();
        json       worlds = json::array();
        for (const auto& id : ids) {
            const bool configured = fs::is_regular_file(worldConfigFile(id), error);
            auto       item       = readWorld(id);
            json       dirs       = json::array();
            bool       created    = false;
            std::uintmax_t bytes      = 0;
            std::int64_t   lastPlayed = 0;
            for (const auto& dir : worldDirs(id)) {
                measureWorld(dir, bytes, lastPlayed);
                dirs.push_back(pathToUtf8(dir));
                created = created || fs::is_regular_file(dir / "level.dat", error);
                if (!configured) {
                    if (const auto name = readText(dir / "levelname.txt"); !name.empty()) {
                        item["name"] = name;
                    }
                }
            }
            item["configured"] = configured;
            item["created"]    = created;
            item["paths"]      = std::move(dirs);
            item["size_bytes"] = bytes;
            if (lastPlayed > 0) {
                item["last_played"] = lastPlayed;
            }
            item["in_use"]     = game.first && game.second == id;
            worlds.push_back(std::move(item));
        }
        return json{{"default_world", kDefaultWorldId}, {"worlds", std::move(worlds)}};
    }

    Result<json> createWorld(const json& params) {
        const auto id = params.value("id", "");
        if (!isWorldId(id)) {
            return makeError(ErrorCode::invalid_argument, "World id must be 1-64 letters, digits, '_', '-' or '.': " + id);
        }
        std::error_code error;
        if (fs::exists(worldConfigFile(id), error) || !worldDirs(id).empty()) {
            return makeError(ErrorCode::invalid_argument, "World " + id + " already exists",
                             "Use nlk world reset to recreate its data, or nlk world remove first");
        }
        auto config = defaultWorld(id);
        if (auto applied = applyWorldOptions(config, params); !applied) {
            return std::move(applied).error();
        }
        if (auto saved = writeJsonFile(worldConfigFile(id), config); !saved) {
            return std::move(saved).error();
        }
        return json{{"world", std::move(config)}};
    }

    // 有则更新、无则创建存档配置（MCDevTool 工程的 .mcdev.json 每次都会下发）：只改给出的选项，保留启用的包。
    // 种子与地形类型只在第一次生成存档数据时生效；游戏规则每次进入存档时由进世界脚本写入。
    Result<json> configureWorld(const json& params) {
        const auto id = params.value("id", "");
        if (!isWorldId(id)) {
            return makeError(ErrorCode::invalid_argument, "World id must be 1-64 letters, digits, '_', '-' or '.': " + id);
        }
        std::error_code error;
        const bool      existed = fs::exists(worldConfigFile(id), error);
        auto            config  = readWorld(id);
        if (auto applied = applyWorldOptions(config, params); !applied) {
            return std::move(applied).error();
        }
        if (auto saved = writeJsonFile(worldConfigFile(id), config); !saved) {
            return std::move(saved).error();
        }
        return json{{"world", std::move(config)}, {"created", !existed}};
    }

    static Result<void> applyWorldOptions(json& config, const json& params) {
        if (const auto name = params.find("name"); name != params.end() && !name->is_null()) {
            if (!name->is_string() || name->get<std::string>().empty()) {
                return makeError(ErrorCode::invalid_argument, "name must be a non-empty string");
            }
            config["name"] = *name;
        }
        if (const auto seed = params.find("seed"); seed != params.end() && !seed->is_null()) {
            const auto text = seed->is_string() ? seed->get<std::string>() : seed->dump();
            if (text.empty() || text.size() > 32) {
                return makeError(ErrorCode::invalid_argument, "seed must be 1-32 characters");
            }
            config["seed"] = text;
        }
        for (const auto& [key, allowed] : kChoiceOptions) {
            if (const auto value = params.find(key); value != params.end() && !value->is_null()) {
                const auto text = value->is_string() ? value->get<std::string>() : std::string();
                if (std::find_if(allowed.begin(), allowed.end(), [&](const char* option) { return text == option; }) == allowed.end()) {
                    std::string list;
                    for (const auto* option : allowed) {
                        list += (list.empty() ? "" : ", ") + std::string(option);
                    }
                    return makeError(ErrorCode::invalid_argument, std::string(key) + " must be one of " + list);
                }
                config[key] = text;
            }
        }
        for (const auto* key : kBoolOptions) {
            if (const auto value = params.find(key); value != params.end() && !value->is_null()) {
                if (!value->is_boolean()) {
                    return makeError(ErrorCode::invalid_argument, std::string(key) + " must be true or false");
                }
                config[key] = *value;
            }
        }
        return {};
    }

    Result<json> removeWorld(const json& params) {
        auto id = existingWorld(params);
        if (!id) {
            return std::move(id).error();
        }
        auto removedDirs = deleteWorldData(id.value());
        if (!removedDirs) {
            return std::move(removedDirs).error();
        }
        std::error_code error;
        fs::remove(worldConfigFile(id.value()), error);
        auto removed = collectPacks();
        (void)cache_.save(cacheFile());
        return json{{"id", id.value()}, {"removed_paths", std::move(removedDirs).value()}, {"removed_packs", std::move(removed)}};
    }

    Result<json> resetWorld(const json& params) {
        auto id = existingWorld(params);
        if (!id) {
            return std::move(id).error();
        }
        auto removedDirs = deleteWorldData(id.value());
        if (!removedDirs) {
            return std::move(removedDirs).error();
        }
        return json{{"id", id.value()}, {"removed_paths", std::move(removedDirs).value()}};
    }

private:
    // ---- 路径 ----------------------------------------------------------------

    fs::path packRoot(const std::string_view type) const {
        return options_.filesDir / "games" / "com.netease" / (type == "resource" ? "resource_packs" : "behavior_packs");
    }
    fs::path syncDir() const { return options_.filesDir / "nl" / "sync"; }
    fs::path cacheFile() const { return syncDir() / "hashes.txt"; }
    fs::path managedFile() const { return syncDir() / "packs.json"; }
    fs::path worldsDir() const { return options_.filesDir / "nl" / "worlds"; }
    fs::path worldConfigFile(const std::string& id) const { return worldsDir() / pathFromUtf8(id + ".json"); }

    std::vector<fs::path> worldDirs(const std::string& id) const {
        std::vector<fs::path> dirs;
        std::error_code       error;
        for (const auto& root : options_.worldRoots) {
            auto dir = root / "minecraftWorlds" / pathFromUtf8(id);
            if (fs::is_directory(dir, error)) {
                dirs.push_back(std::move(dir));
            }
        }
        return dirs;
    }

    Result<fs::path> packDir(const json& pack) const {
        const auto type = pack.value("type", "");
        const auto name = pack.value("name", "");
        if (type != "behavior" && type != "resource") {
            return makeError(ErrorCode::invalid_argument, "type must be \"behavior\" or \"resource\"");
        }
        if (!isSafeName(name)) {
            return makeError(ErrorCode::invalid_argument, "name must be a pack directory name: " + name);
        }
        return packRoot(type) / pathFromUtf8(name);
    }

    // ---- 状态 ----------------------------------------------------------------

    void loadCache() {
        if (!cacheLoaded_) {
            cache_.load(cacheFile());
            cacheLoaded_ = true;
        }
    }

    // {游戏是否在运行, 所在存档}
    std::pair<bool, std::string> currentGame() const {
        const auto game  = options_.gameState ? options_.gameState() : json::object();
        const auto phase = game.is_object() ? game.value("phase", "none") : std::string("none");
        const bool live  = phase != "none" && phase != "exited" && !phase.empty();
        return {live, live ? game.value("world_id", "") : std::string()};
    }

    Result<std::string> worldParam(const json& params) const {
        const auto id = params.value("world", std::string(kDefaultWorldId));
        if (!isWorldId(id)) {
            return makeError(ErrorCode::invalid_argument, "world must be a world id: " + id);
        }
        return id;
    }

    Result<std::string> existingWorld(const json& params) const {
        const auto id = params.value("id", "");
        if (!isWorldId(id)) {
            return makeError(ErrorCode::invalid_argument, "World id must be 1-64 letters, digits, '_', '-' or '.': " + id);
        }
        std::error_code error;
        if (!fs::exists(worldConfigFile(id), error) && worldDirs(id).empty()) {
            return makeError(ErrorCode::invalid_argument, "No world named " + id, "nlk world list shows the worlds on the phone");
        }
        if (const auto game = currentGame(); game.first && game.second == id) {
            return makeError(ErrorCode::game_world_not_ready, "The game is using world " + id, "Run nlk stop first");
        }
        return id;
    }

    json readWorld(const std::string& id) const {
        auto config = readJsonFile(worldConfigFile(id));
        auto merged = defaultWorld(id);
        if (config.is_object()) {
            merged.update(config);
        }
        merged["id"] = id;
        return merged;
    }

    // 删不干净时报错：否则调用方以为空间已经腾出来了
    Result<json> deleteWorldData(const std::string& id) {
        json removed = json::array();
        for (const auto& dir : worldDirs(id)) {
            std::error_code error;
            fs::remove_all(dir, error);
            if (error) {
                return makeError(ErrorCode::internal_error, "Cannot delete " + pathToUtf8(dir) + ": " + error.message());
            }
            removed.push_back(pathToUtf8(dir));
        }
        return removed;
    }

    std::set<std::pair<std::string, std::string>> readManaged() const {
        std::set<std::pair<std::string, std::string>> managed;
        const auto                                    state = readJsonFile(managedFile());
        if (!state.is_object()) {
            return managed;
        }
        for (const auto& pack : state.value("packs", json::array())) {
            if (pack.is_object()) {
                managed.insert({pack.value("type", ""), pack.value("name", "")});
            }
        }
        // 旧格式（一份全局启用列表）：这些包都算同步过的包
        for (const auto& [key, type] : {std::pair{"behavior_packs", "behavior"}, std::pair{"resource_packs", "resource"}}) {
            for (const auto& name : state.value(key, json::array())) {
                if (name.is_string()) {
                    managed.insert({type, name.get<std::string>()});
                }
            }
        }
        return managed;
    }

    Result<void> writeManaged(const std::set<std::pair<std::string, std::string>>& managed) const {
        json packs = json::array();
        for (const auto& [type, name] : managed) {
            packs.push_back({{"type", type}, {"name", name}});
        }
        return writeJsonFile(managedFile(), json{{"packs", std::move(packs)}});
    }

    // 回收：同步过、但没有任何存档启用的包
    json collectPacks() {
        std::set<std::pair<std::string, std::string>> used;
        std::error_code                               error;
        for (const auto& entry : fs::directory_iterator(worldsDir(), error)) {
            const auto config = readJsonFile(entry.path());
            if (!config.is_object()) {
                continue;
            }
            for (const auto& [key, type] : {std::pair{"behavior_packs", "behavior"}, std::pair{"resource_packs", "resource"}}) {
                for (const auto& name : config.value(key, json::array())) {
                    if (name.is_string()) {
                        used.insert({type, name.get<std::string>()});
                    }
                }
            }
        }
        auto managed = readManaged();
        json removed = json::array();
        for (auto it = managed.begin(); it != managed.end();) {
            if (used.contains(*it) || !isSafeName(it->second) || (it->first != "behavior" && it->first != "resource")) {
                ++it;
                continue;
            }
            const auto dir = packRoot(it->first) / pathFromUtf8(it->second);
            fs::remove_all(dir, error);
            registered_.erase(*it);
            loadCache();
            cache_.pruneUnder(dir);
            removed.push_back({{"type", it->first}, {"name", it->second}});
            it = managed.erase(it);
        }
        (void)writeManaged(managed);
        return removed;
    }

public:
    // 上传流里的一个文件：校验类型、包名与路径，建好目录，返回 {目标文件, 临时文件}。
    // 包在写入第一个文件前就登记为同步包：即使 PC 在 sync.commit 之前中断，没有存档启用它时也会被回收。
    Result<std::pair<fs::path, fs::path>> prepareFile(const json& header) {
        auto dir = packDir(header);
        if (!dir) {
            return std::move(dir).error();
        }
        const std::pair<std::string, std::string> pack{header.value("type", ""), header.value("name", "")};
        if (!registered_.contains(pack)) {
            auto managed = readManaged();
            if (managed.insert(pack).second) {
                if (auto saved = writeManaged(managed); !saved) {
                    return std::move(saved).error();
                }
            }
            registered_.insert(pack);
        }
        const auto path = header.value("path", "");
        if (!isSafeRelativePath(path) || path.ends_with(kPartSuffix)) {
            return makeError(ErrorCode::invalid_argument, "path must be a relative path inside the pack: " + path);
        }
        const auto target = joinRelative(dir.value(), path);
        auto       part   = target;
        part += pathFromUtf8(kPartSuffix);
        std::error_code error;
        fs::create_directories(target.parent_path(), error);
        if (error) {
            return makeError(ErrorCode::internal_error, "Cannot create " + pathToUtf8(target.parent_path()) + ": " + error.message());
        }
        return std::pair{target, part};
    }

    void rememberFile(const fs::path& target, const std::uint64_t size, std::string hash) {
        loadCache();
        cache_.put(target, size, fileMtime(target), std::move(hash));
    }

    void saveCache() { (void)cache_.save(cacheFile()); }

    // 待取回的文件（截图等）：<filesDir>/nl/outbox/<name>，name 不能含路径
    Result<fs::path> outboxFile(const std::string& name) const {
        if (!isSafeName(name)) {
            return makeError(ErrorCode::invalid_argument, "name must be a file name in the outbox: " + name);
        }
        auto file = options_.filesDir / "nl" / "outbox" / pathFromUtf8(name);
        std::error_code error;
        if (!fs::is_regular_file(file, error)) {
            return makeError(ErrorCode::invalid_argument, "No file named " + name + " is waiting to be fetched");
        }
        return file;
    }

    [[nodiscard]] std::function<void(const json&)> uploadProgress() const { return options_.onUploadProgress; }

private:
    StoreOptions options_;
    std::set<std::pair<std::string, std::string>> registered_; // 本进程里确认已登记过的包
    HashCache    cache_;
    bool         cacheLoaded_ = false;
    // sync.manifest 分页时第一页扫描的结果，取完最后一页时丢弃
    struct ManifestScan {
        std::string                                          key;   // 存档 + 请求的包
        std::vector<std::pair<bool, std::vector<FileEntry>>> packs; // 每个请求的包：目录是否存在、文件（按路径排序）
    };
    std::optional<ManifestScan> manifestScan_;
};

// 上传流（PC 经数据通道发来，kind "sync.upload"）：一串记录 [u32 BE 头长度][头 JSON][内容]，
// 头 JSON 为 {type, name, path, size, hash}；codec 为 zstd 时整条记录流是一个 zstd 帧，边收边解压。
// 边收边写临时文件、边算指纹，一个文件收完即校验并替换原文件。
// PC 发完后关闭通道；这里处理完回 CLOSE {ok, completed, bytes}，出错时立即回 CLOSE {ok:false, code, message}。
class UploadReceiver : public std::enable_shared_from_this<UploadReceiver> {
public:
    UploadReceiver(std::shared_ptr<Store> store, std::weak_ptr<link::MuxSession> mux, const std::uint32_t channel, const bool zstd,
                   const json& meta, std::function<void(const json&)> progress)
        : store_(std::move(store)), mux_(std::move(mux)), channel_(channel), dctx_(zstd ? ZSTD_createDCtx() : nullptr),
          totalFiles_(meta.value("files", std::uint64_t{0})), totalBytes_(meta.value("bytes", std::uint64_t{0})),
          progress_(std::move(progress)) {
        report({{"phase", "start"}, {"files", totalFiles_}, {"bytes", totalBytes_}});
    }

    ~UploadReceiver() {
        discardPart();
        if (dctx_ != nullptr) {
            ZSTD_freeDCtx(dctx_);
        }
    }

    link::ChannelHandlers handlers() {
        link::ChannelHandlers handlers;
        handlers.onData = [self = shared_from_this()](Bytes payload) { self->onData(payload); };
        handlers.onClosed = [self = shared_from_this()](const json& info) { self->onPeerClosed(info); };
        return handlers;
    }

private:
    static constexpr std::size_t kMaxHeader = 64U * 1024U;

    void onData(const Bytes& payload) {
        if (failed_) {
            return;
        }
        if (dctx_ == nullptr) {
            consume(payload);
            return;
        }
        ZSTD_inBuffer input{payload.data(), payload.size(), 0};
        while (!failed_ && input.pos < input.size) {
            ZSTD_outBuffer output{decoded_.data(), decoded_.size(), 0};
            frameLeft_ = ZSTD_decompressStream(dctx_, &output, &input);
            if (ZSTD_isError(frameLeft_)) {
                fail(makeError(ErrorCode::protocol_error, std::string("zstd stream is corrupt: ") + ZSTD_getErrorName(frameLeft_)));
                return;
            }
            consume(std::span<const std::uint8_t>(decoded_.data(), output.pos));
            if (frameLeft_ == 0 && input.pos < input.size) {
                fail(makeError(ErrorCode::protocol_error, "data after the end of the zstd stream"));
                return;
            }
        }
        // 输入用完后解压器里可能还留着已解出、未吐出的数据
        while (!failed_ && frameLeft_ != 0) {
            ZSTD_inBuffer  empty{nullptr, 0, 0};
            ZSTD_outBuffer output{decoded_.data(), decoded_.size(), 0};
            frameLeft_ = ZSTD_decompressStream(dctx_, &output, &empty);
            if (ZSTD_isError(frameLeft_)) {
                fail(makeError(ErrorCode::protocol_error, std::string("zstd stream is corrupt: ") + ZSTD_getErrorName(frameLeft_)));
                return;
            }
            if (output.pos == 0) {
                break; // 需要更多输入
            }
            consume(std::span<const std::uint8_t>(decoded_.data(), output.pos));
        }
    }

    void consume(const std::span<const std::uint8_t> payload) {
        std::size_t offset = 0;
        while (!failed_ && offset < payload.size()) {
            if (state_ == State::body) {
                const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, payload.size() - offset));
                const std::span<const std::uint8_t> chunk(payload.data() + offset, take);
                out_.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
                hasher_.update(chunk);
                remaining_ -= take;
                bytes_ += take;
                offset += take;
                if (!out_) {
                    fail(makeError(ErrorCode::internal_error, "Cannot write " + pathToUtf8(part_)));
                    return;
                }
                if (remaining_ == 0) {
                    finishFile();
                } else {
                    reportProgress(false); // 大文件中途也更新进度
                }
                continue;
            }
            // 头长度与头 JSON 可能跨帧：先攒在 pending_ 里
            const std::size_t want = state_ == State::length ? 4 : headerSize_;
            const auto        take = std::min(want - pending_.size(), payload.size() - offset);
            pending_.insert(pending_.end(), payload.begin() + static_cast<std::ptrdiff_t>(offset),
                            payload.begin() + static_cast<std::ptrdiff_t>(offset + take));
            offset += take;
            if (pending_.size() < want) {
                continue;
            }
            if (state_ == State::length) {
                headerSize_ = readU32BE(pending_);
                pending_.clear();
                if (headerSize_ == 0 || headerSize_ > kMaxHeader) {
                    fail(makeError(ErrorCode::protocol_error, "bad upload record header length"));
                    return;
                }
                state_ = State::header;
            } else {
                startFile();
            }
        }
    }

    void startFile() {
        header_ = json::parse(asText(pending_), nullptr, false);
        pending_.clear();
        if (!header_.is_object() || !header_.contains("size") || !header_["size"].is_number_unsigned()) {
            fail(makeError(ErrorCode::protocol_error, "bad upload record header"));
            return;
        }
        auto paths = store_->prepareFile(header_);
        if (!paths) {
            fail(std::move(paths).error());
            return;
        }
        target_ = paths.value().first;
        part_   = paths.value().second;
        out_.open(part_, std::ios::binary | std::ios::trunc);
        if (!out_) {
            fail(makeError(ErrorCode::internal_error, "Cannot write " + pathToUtf8(part_)));
            return;
        }
        hasher_    = ContentHasher();
        remaining_ = header_["size"].get<std::uint64_t>();
        state_     = State::body;
        if (remaining_ == 0) {
            finishFile();
        }
    }

    void finishFile() {
        out_.close();
        state_ = State::length;
        if (hasher_.hex() != header_.value("hash", "")) {
            fail(makeError(ErrorCode::protocol_error, "content of " + header_.value("path", "") + " does not match its hash after transfer",
                           "The file changed while syncing; run nlk sync again"));
            return;
        }
        std::error_code error;
        fs::rename(part_, target_, error); // 同一目录内改名：覆盖旧文件
        if (error) {
            fail(makeError(ErrorCode::internal_error, "Cannot replace " + pathToUtf8(target_) + ": " + error.message()));
            return;
        }
        part_.clear();
        store_->rememberFile(target_, header_["size"].get<std::uint64_t>(), header_.value("hash", ""));
        ++completed_;
        reportProgress(false);
    }

    void reportProgress(const bool force) {
        const auto now = std::chrono::steady_clock::now();
        if (!force && now - lastReport_ < std::chrono::milliseconds(200)) {
            return;
        }
        lastReport_ = now;
        report({{"phase", "progress"}, {"completed", completed_}, {"files", totalFiles_}, {"bytes_done", bytes_}, {"bytes", totalBytes_}});
    }

    void report(const json& event) const {
        if (progress_) {
            progress_(event);
        }
    }

    void onPeerClosed(const json& info) {
        if (failed_) {
            return;
        }
        if (info.contains("code")) { // 会话断开或 PC 放弃：丢掉半成品，回一次关闭让两端都释放通道
            failed_ = true;
            discardPart();
            store_->saveCache();
            report({{"phase", "failed"}, {"message", info.value("message", std::string("the upload was cancelled"))}});
            if (auto mux = mux_.lock()) {
                mux->closeChannel(channel_, {{"ok", false}, {"code", "cancelled"}, {"message", "the upload was cancelled"}});
            }
            return;
        }
        if (state_ != State::length || !pending_.empty() || (dctx_ != nullptr && frameLeft_ != 0)) {
            fail(makeError(ErrorCode::protocol_error, "the upload ended in the middle of a file"));
            return;
        }
        store_->saveCache();
        report({{"phase", "done"}, {"completed", completed_}, {"bytes", bytes_}});
        if (auto mux = mux_.lock()) {
            mux->closeChannel(channel_, {{"ok", true}, {"completed", completed_}, {"bytes", bytes_}});
        }
    }

    void fail(const Error& error) {
        failed_ = true;
        discardPart();
        store_->saveCache();
        report({{"phase", "failed"}, {"message", error.message}});
        if (auto mux = mux_.lock()) {
            mux->closeChannel(channel_, {{"ok", false}, {"code", std::string(toString(error.code))}, {"message", error.message},
                                         {"hint", error.hint}, {"completed", completed_}});
        }
    }

    void discardPart() {
        if (!part_.empty()) {
            out_.close();
            std::error_code ignored;
            fs::remove(part_, ignored);
            part_.clear();
        }
    }

    enum class State { length, header, body };

    std::shared_ptr<Store>          store_;
    std::weak_ptr<link::MuxSession> mux_;
    std::uint32_t                   channel_;
    ZSTD_DCtx*                      dctx_ = nullptr;
    std::size_t                     frameLeft_ = 1; // ZSTD_decompressStream 的返回值：0 表示帧已完整结束
    std::vector<std::uint8_t>       decoded_ = std::vector<std::uint8_t>(ZSTD_DStreamOutSize());
    State                           state_      = State::length;
    Bytes                           pending_;
    std::uint32_t                   headerSize_ = 0;
    json                            header_;
    fs::path                        target_;
    fs::path                        part_;
    std::ofstream                   out_;
    ContentHasher                   hasher_;
    std::uint64_t                   remaining_ = 0;
    std::uint64_t                   bytes_     = 0;
    std::size_t                     completed_ = 0;
    bool                            failed_    = false;
    std::uint64_t                   totalFiles_ = 0;
    std::uint64_t                   totalBytes_ = 0;
    std::function<void(const json&)> progress_;
    std::chrono::steady_clock::time_point lastReport_{};
};

// 取回流（PC 打开 kind "file.fetch" {name}）：把 outbox 里的一个文件按信用发回，发完回 CLOSE {ok, size, hash}
// 并删除这个文件；出错时 CLOSE {ok:false, code, message}。PC 中途关闭时停止发送，文件保留到下次清理。
class FileSender : public std::enable_shared_from_this<FileSender> {
public:
    FileSender(std::weak_ptr<link::MuxSession> mux, const std::uint32_t channel, Result<fs::path> file)
        : mux_(std::move(mux)), channel_(channel), file_(std::move(file)) {}

    link::ChannelHandlers handlers() {
        link::ChannelHandlers handlers;
        handlers.onWritable = [weak = weak_from_this()] {
            if (auto self = weak.lock()) {
                self->pump();
            }
        };
        handlers.onClosed = [self = shared_from_this()](const json&) {
            if (!self->finished_) { // PC 中途放弃：停止发送并回一次关闭，两端都释放通道
                self->finished_ = true;
                if (auto mux = self->mux_.lock()) {
                    mux->closeChannel(self->channel_, {{"ok", false}, {"code", "cancelled"}});
                }
            }
        };
        return handlers;
    }

private:
    static constexpr std::size_t kFrameBytes = 64U * 1024U;

    void pump() {
        auto mux = mux_.lock();
        if (!mux || finished_) {
            return;
        }
        if (!opened_) {
            opened_ = true;
            if (!file_) {
                finish(*mux, {{"ok", false}, {"code", std::string(toString(file_.error().code))}, {"message", file_.error().message}});
                return;
            }
            std::error_code error;
            remaining_ = fs::file_size(file_.value(), error);
            size_      = remaining_;
            in_.open(file_.value(), std::ios::binary);
            if (error || !in_) {
                finish(*mux, {{"ok", false}, {"code", "internal_error"}, {"message", "Cannot read " + pathToUtf8(file_.value())}});
                return;
            }
        }
        while (remaining_ > 0) {
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>({mux->credit(channel_), kFrameBytes, remaining_}));
            if (take == 0) {
                return; // 等 PC 归还信用
            }
            buffer_.resize(take);
            in_.read(reinterpret_cast<char*>(buffer_.data()), static_cast<std::streamsize>(take));
            if (static_cast<std::size_t>(in_.gcount()) != take) {
                finish(*mux, {{"ok", false}, {"code", "internal_error"}, {"message", "The file shrank while it was being sent"}});
                return;
            }
            if (!mux->send(channel_, buffer_)) {
                return; // 链路已断：会话关闭时通道随之结束
            }
            hasher_.update(buffer_);
            remaining_ -= take;
        }
        in_.close();
        std::error_code ignored;
        fs::remove(file_.value(), ignored);
        finish(*mux, {{"ok", true}, {"size", size_}, {"hash", hasher_.hex()}});
    }

    void finish(link::MuxSession& mux, const json& info) {
        finished_ = true;
        mux.closeChannel(channel_, info);
    }

    std::weak_ptr<link::MuxSession> mux_;
    std::uint32_t                   channel_;
    Result<fs::path>                file_;
    std::ifstream                   in_;
    Bytes                           buffer_;
    ContentHasher                   hasher_;
    std::uint64_t                   remaining_ = 0;
    std::uint64_t                   size_      = 0;
    bool                            opened_    = false;
    bool                            finished_  = false;
};

link::RpcMethod wrap(std::shared_ptr<Store> store, Result<json> (Store::*method)(const json&)) {
    return [store = std::move(store), method](const json& params, const link::RpcReply& reply) {
        if (!params.is_object()) {
            reply(makeError(ErrorCode::invalid_argument, "params must be an object"));
            return;
        }
        try {
            reply(((*store).*method)(params));
        } catch (const std::exception& error) { // json 类型不符、文件系统异常
            reply(makeError(ErrorCode::invalid_argument, error.what()));
        }
    };
}

} // namespace

link::ChannelAcceptor addStoreMethods(link::RpcMethodTable& table, StoreOptions options) {
    auto store = std::make_shared<Store>(std::move(options));
    table["sync.manifest"] = wrap(store, &Store::manifest);
    table["sync.delete"]   = wrap(store, &Store::remove);
    table["sync.commit"]   = wrap(store, &Store::commit);
    table["world.list"]    = wrap(store, &Store::listWorlds);
    table["world.create"]  = wrap(store, &Store::createWorld);
    table["world.configure"] = wrap(store, &Store::configureWorld);
    table["world.remove"]  = wrap(store, &Store::removeWorld);
    table["world.reset"]   = wrap(store, &Store::resetWorld);
    return [store](std::weak_ptr<link::MuxSession> mux, const std::uint32_t channel, const json& meta) -> std::optional<link::ChannelHandlers> {
        if (meta.value("kind", "") == kFetchChannelKind) {
            return std::make_shared<FileSender>(std::move(mux), channel, store->outboxFile(meta.value("name", "")))->handlers();
        }
        const auto codec = meta.value("codec", "none");
        if (meta.value("kind", "") != kUploadChannelKind || (codec != "none" && codec != "zstd")) {
            return std::nullopt;
        }
        return std::make_shared<UploadReceiver>(store, std::move(mux), channel, codec == "zstd", meta, store->uploadProgress())->handlers();
    };
}

} // namespace nl::agent
