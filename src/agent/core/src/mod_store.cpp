#include "netherlink/agent/mod_store.hpp"

#include "netherlink/common/bytes.hpp"
#include "netherlink/common/file_tree.hpp"

#include <algorithm>
#include <fstream>

#include <system_error>

namespace nl::agent {

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;

constexpr std::string_view kPartSuffix = ".nlpart"; // 正在接收的文件，校验通过后改名为正式文件名

class ModStore {
public:
    explicit ModStore(fs::path filesDir) : files_(std::move(filesDir)) {}

    Result<json> manifest(const json& params) const {
        json packs = json::array();
        for (const auto& pack : params.value("packs", json::array())) {
            auto dir = packDir(pack);
            if (!dir) {
                return std::move(dir).error();
            }
            std::error_code error;
            const bool      exists = fs::is_directory(dir.value(), error);
            auto files = scanFileTree(dir.value(), [](std::string_view, const std::string_view name, const bool directory) {
                return !directory && name.ends_with(kPartSuffix);
            });
            if (!files) {
                return std::move(files).error();
            }
            json list = json::array();
            for (const auto& file : files.value()) {
                list.push_back({{"path", file.path}, {"size", file.size}, {"hash", file.hash}});
            }
            packs.push_back({{"type", pack.value("type", "")}, {"name", pack.value("name", "")}, {"exists", exists}, {"files", std::move(list)}});
        }
        return json{{"packs", std::move(packs)}, {"active", readActive()}};
    }

    Result<json> write(const json& params) const {
        auto dir = packDir(params);
        if (!dir) {
            return std::move(dir).error();
        }
        const auto path = params.value("path", "");
        if (!isSafeRelativePath(path) || path.ends_with(kPartSuffix)) {
            return makeError(ErrorCode::invalid_argument, "path must be a relative path inside the pack: " + path);
        }
        const auto offset = params.value("offset", std::uint64_t{0});
        const auto size   = params.value("size", std::uint64_t{0});
        const auto hash   = params.value("hash", "");
        auto       data   = fromBase64(params.value("data", ""));
        if (!data) {
            return makeError(ErrorCode::invalid_argument, "data must be base64");
        }
        if (offset + data->size() > size) {
            return makeError(ErrorCode::invalid_argument, "chunk goes past the declared size");
        }
        const auto target = joinRelative(dir.value(), path);
        auto       part   = target;
        part += pathFromUtf8(kPartSuffix);

        std::error_code error;
        fs::create_directories(target.parent_path(), error);
        if (error) {
            return makeError(ErrorCode::internal_error, "Cannot create " + pathToUtf8(target.parent_path()) + ": " + error.message());
        }
        if (offset == 0) {
            fs::remove(part, error);
        } else if (const auto current = fs::file_size(part, error); error || current != offset) {
            // 分块必须按顺序到达；中间断过的话由 PC 从头重发这个文件
            return makeError(ErrorCode::protocol_error, "chunk offset " + std::to_string(offset) + " does not follow the received part of " + path);
        }
        {
            std::ofstream out(part, std::ios::binary | std::ios::app);
            out.write(reinterpret_cast<const char*>(data->data()), static_cast<std::streamsize>(data->size()));
            if (!out) {
                return makeError(ErrorCode::internal_error, "Cannot write " + pathToUtf8(part));
            }
        }
        if (offset + data->size() < size) {
            return json{{"done", false}};
        }
        auto received = hashFile(part, path);
        if (!received) {
            return std::move(received).error();
        }
        if (received.value().size != size || received.value().hash != hash) {
            fs::remove(part, error);
            return makeError(ErrorCode::protocol_error, "content of " + path + " does not match its hash after transfer");
        }
        fs::rename(part, target, error); // 同一目录内改名：覆盖旧文件
        if (error) {
            return makeError(ErrorCode::internal_error, "Cannot replace " + pathToUtf8(target) + ": " + error.message());
        }
        return json{{"done", true}};
    }

    Result<json> remove(const json& params) const {
        auto dir = packDir(params);
        if (!dir) {
            return std::move(dir).error();
        }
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
            // 删掉因此变空的目录，直到包目录为止
            for (auto parent = file.parent_path(); parent != dir.value() && fs::is_empty(parent, error) && !error;
                 parent      = parent.parent_path()) {
                fs::remove(parent, error);
            }
        }
        return json{{"deleted", std::move(deleted)}};
    }

    Result<json> commit(const json& params) const {
        json active = json::object();
        for (const auto* key : {"behavior_packs", "resource_packs"}) {
            json names = json::array();
            for (const auto& name : params.value(key, json::array())) {
                if (!name.is_string() || !isSafeName(name.get<std::string>())) {
                    return makeError(ErrorCode::invalid_argument, std::string(key) + " must be a list of pack names");
                }
                names.push_back(name);
            }
            active[key] = std::move(names);
        }
        // 只删除之前由同步启用、这次不再启用的包；包目录里其他来源的包不动
        json       removed  = json::array();
        const json previous = readActive();
        for (const auto& [key, type] : {std::pair{"behavior_packs", "behavior"}, std::pair{"resource_packs", "resource"}}) {
            const auto& now = active[key];
            for (const auto& name : previous.value(key, json::array())) {
                if (!name.is_string() || !isSafeName(name.get<std::string>()) || std::find(now.begin(), now.end(), name) != now.end()) {
                    continue;
                }
                std::error_code error;
                fs::remove_all(packRoot(type) / pathFromUtf8(name.get<std::string>()), error);
                removed.push_back({{"type", type}, {"name", name}});
            }
        }
        const auto file = stateFile();
        auto       temp = file;
        temp += ".tmp";
        std::error_code error;
        fs::create_directories(file.parent_path(), error);
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << active.dump(2);
            if (!out) {
                return makeError(ErrorCode::internal_error, "Cannot write " + pathToUtf8(temp));
            }
        }
        fs::rename(temp, file, error);
        if (error) {
            return makeError(ErrorCode::internal_error, "Cannot replace " + pathToUtf8(file) + ": " + error.message());
        }
        return json{{"active", std::move(active)}, {"removed", std::move(removed)}};
    }

private:
    fs::path packRoot(const std::string_view type) const {
        return files_ / "games" / "com.netease" / (type == "resource" ? "resource_packs" : "behavior_packs");
    }

    fs::path stateFile() const { return files_ / "nl" / "sync" / "packs.json"; }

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

    json readActive() const {
        std::ifstream in(stateFile(), std::ios::binary);
        json          state = in ? json::parse(in, nullptr, false) : json::object();
        if (!state.is_object()) {
            state = json::object();
        }
        for (const auto* key : {"behavior_packs", "resource_packs"}) {
            if (!state.contains(key) || !state[key].is_array()) {
                state[key] = json::array();
            }
        }
        return state;
    }

    fs::path files_;
};

link::RpcMethod wrap(std::shared_ptr<const ModStore> store, Result<json> (ModStore::*method)(const json&) const) {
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

void addSyncMethods(link::RpcMethodTable& table, fs::path filesDir) {
    auto store = std::make_shared<const ModStore>(std::move(filesDir));
    table["sync.manifest"] = wrap(store, &ModStore::manifest);
    table["sync.write"]    = wrap(store, &ModStore::write);
    table["sync.delete"]   = wrap(store, &ModStore::remove);
    table["sync.commit"]   = wrap(store, &ModStore::commit);
}

} // namespace nl::agent
