// nlk sync 的两端逻辑：PC 侧扫描与差异（host::mod_sync），手机侧存储（agent::mod_store）。
// 手机侧方法与平台无关，这里直接在 PC 上调用，按 CLI 的顺序走完一次同步再核对结果。

#include "netherlink/agent/mod_store.hpp"
#include "netherlink/common/bytes.hpp"
#include "netherlink/common/file_tree.hpp"
#include "netherlink/host/mod_sync.hpp"
#include "test_support.hpp"

#include <chrono>
#include <fstream>

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;

void writeFile(const fs::path& file, const std::string& content) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << content;
}

std::string readFile(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct Fixture {
    fs::path                 root;
    fs::path                 mod;
    fs::path                 phone;
    nl::link::RpcMethodTable methods;

    Fixture() {
        root  = fs::temp_directory_path() / ("nl-sync-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        mod   = root / "MyMod";
        phone = root / "files";
        nl::agent::addSyncMethods(methods, phone);
        writeFile(mod / "behavior_pack_a" / "manifest.json",
                  R"({"format_version":1,"header":{"name":"a"},"modules":[{"type":"data"}]} // 注释)");
        writeFile(mod / "behavior_pack_a" / "aScripts" / "__init__.py", "");
        writeFile(mod / "behavior_pack_a" / "aScripts" / "modMain.py", "def value():\n    return 1\n");
        writeFile(mod / "behavior_pack_a" / "entities" / "a.json", "{}");
        writeFile(mod / "behavior_pack_a" / "aScripts" / "modMain.pyc", "junk");
        writeFile(mod / "behavior_pack_a" / ".git" / "HEAD", "junk");
        writeFile(mod / "resource_pack_a" / "manifest.json", R"({"modules":[{"type":"resources"}]})");
        writeFile(mod / "resource_pack_a" / "textures" / "a.png", std::string(1500 * 1024, 'x')); // 超过一块，要分块
    }

    ~Fixture() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    nl::Result<json> call(const std::string& method, const json& params) {
        std::optional<nl::Result<json>> result;
        methods.at(method)(params, [&](nl::Result<json> value) { result.emplace(std::move(value)); });
        return std::move(*result); // 手机侧方法同步回复
    }

    // 按 CLI 的顺序：清单 → 差异 → 分块上传 → 删除 → 提交；返回差异
    nl::host::SyncPlan sync() {
        auto packs = nl::host::scanModDir(mod);
        CHECK(packs.ok());
        auto remote = call("sync.manifest", nl::host::manifestRequest(packs.value()));
        CHECK(remote.ok());
        auto plan = nl::host::planSync(packs.value(), remote.value());
        for (std::size_t index = 0; index < plan.packs.size(); ++index) {
            const auto& pack = packs.value()[index];
            for (const auto& file : plan.packs[index].upload) {
                const auto  content = readFile(nl::joinRelative(pack.dir, file.path));
                std::size_t offset  = 0;
                do {
                    const auto length = std::min<std::size_t>(512 * 1024, content.size() - offset);
                    const auto sent   = call("sync.write", {{"type", pack.type}, {"name", pack.name}, {"path", file.path},
                                                            {"offset", offset}, {"size", file.size}, {"hash", file.hash},
                                                            {"data", nl::toBase64(nl::asBytes(std::string_view(content).substr(offset, length)))}});
                    CHECK(sent.ok());
                    offset += length;
                } while (offset < content.size());
            }
            if (!plan.packs[index].remove.empty()) {
                CHECK(call("sync.delete", {{"type", pack.type}, {"name", pack.name}, {"paths", plan.packs[index].remove}}).ok());
            }
        }
        CHECK(call("sync.commit", nl::host::activePacks(packs.value())).ok());
        return plan;
    }

    fs::path behavior(const std::string& name) const { return phone / "games" / "com.netease" / "behavior_packs" / name; }
    fs::path resource(const std::string& name) const { return phone / "games" / "com.netease" / "resource_packs" / name; }
};

void scanFindsPacks() {
    Fixture fixture;
    auto    packs = nl::host::scanModDir(fixture.mod);
    CHECK(packs.ok());
    CHECK(packs.value().size() == 2);
    CHECK(packs.value()[0].name == "behavior_pack_a" && packs.value()[0].type == "behavior");
    CHECK(packs.value()[1].name == "resource_pack_a" && packs.value()[1].type == "resource");
    std::vector<std::string> paths;
    for (const auto& file : packs.value()[0].files) {
        paths.push_back(file.path);
    }
    // 不含 .pyc 与隐藏目录
    CHECK((paths == std::vector<std::string>{"aScripts/__init__.py", "aScripts/modMain.py", "entities/a.json", "manifest.json"}));

    // 直接指向一个包也可以
    auto single = nl::host::scanModDir(fixture.mod / "resource_pack_a");
    CHECK(single.ok() && single.value().size() == 1 && single.value()[0].type == "resource");

    CHECK(!nl::host::scanModDir(fixture.root / "missing").ok());
    fs::create_directories(fixture.root / "empty");
    CHECK(!nl::host::scanModDir(fixture.root / "empty").ok());
}

void moduleNames() {
    CHECK(nl::host::pythonModuleName("aScripts/modMain.py") == "aScripts.modMain");
    CHECK(nl::host::pythonModuleName("aScripts/__init__.py") == "aScripts");
    CHECK(nl::host::pythonModuleName("a/b/c.py") == "a.b.c");
    CHECK(nl::host::pythonModuleName("a/b.json").empty());
}

void fullSyncThenIncremental() {
    Fixture fixture;
    const auto first = fixture.sync();
    CHECK(first.uploadFiles == 6);
    CHECK(first.packs[0].added && first.packs[1].added);
    CHECK(first.reload == "addons"); // 新包要重进存档
    CHECK(readFile(fixture.behavior("behavior_pack_a") / "aScripts" / "modMain.py") == "def value():\n    return 1\n");
    CHECK(fs::file_size(fixture.resource("resource_pack_a") / "textures" / "a.png") == 1500 * 1024);
    CHECK(!fs::exists(fixture.behavior("behavior_pack_a") / "aScripts" / "modMain.pyc"));
    const auto active = json::parse(readFile(fixture.phone / "nl" / "sync" / "packs.json"));
    CHECK(active["behavior_packs"] == json::array({"behavior_pack_a"}));
    CHECK(active["resource_packs"] == json::array({"resource_pack_a"}));

    // 没有变化
    const auto again = fixture.sync();
    CHECK(again.uploadFiles == 0 && again.removeFiles == 0 && !again.activeChanged);
    CHECK(again.reload == "none");

    // 只改 .py：精确热更这个模块
    writeFile(fixture.mod / "behavior_pack_a" / "aScripts" / "modMain.py", "def value():\n    return 2\n");
    const auto python = fixture.sync();
    CHECK(python.uploadFiles == 1);
    CHECK(python.reload == "python");
    CHECK(python.pythonModules == std::vector<std::string>{"aScripts.modMain"});
    CHECK(readFile(fixture.behavior("behavior_pack_a") / "aScripts" / "modMain.py") == "def value():\n    return 2\n");

    // 删文件、改资源：重进存档
    fs::remove(fixture.mod / "behavior_pack_a" / "entities" / "a.json");
    writeFile(fixture.mod / "resource_pack_a" / "textures" / "a.png", "small");
    const auto mixed = fixture.sync();
    CHECK(mixed.removeFiles == 1 && mixed.uploadFiles == 1);
    CHECK(mixed.reload == "addons");
    CHECK(!fs::exists(fixture.behavior("behavior_pack_a") / "entities")); // 变空的目录一起删掉
    CHECK(readFile(fixture.resource("resource_pack_a") / "textures" / "a.png") == "small");

    // 本地删掉整个包：手机上的包目录与启用记录一起删除
    fs::remove_all(fixture.mod / "resource_pack_a");
    const auto dropped = fixture.sync();
    CHECK(dropped.removedPacks.size() == 1 && dropped.activeChanged && dropped.reload == "addons");
    CHECK(!fs::exists(fixture.resource("resource_pack_a")));
    CHECK(fs::exists(fixture.behavior("behavior_pack_a")));
}

void phoneRejectsBadRequests() {
    Fixture fixture;
    const json chunk{{"type", "behavior"}, {"name", "p"}, {"offset", 0}, {"size", 3}, {"hash", "x"}, {"data", nl::toBase64(nl::asBytes("abc"))}};
    for (const auto* path : {"../escape.py", "/abs.py", "a/../../b", "a\\b", "c:x", ""}) {
        auto params    = chunk;
        params["path"] = path;
        CHECK(!fixture.call("sync.write", params).ok());
    }
    auto badName    = chunk;
    badName["name"] = "..";
    badName["path"] = "a.py";
    CHECK(!fixture.call("sync.write", badName).ok());
    auto badType    = chunk;
    badType["type"] = "world";
    badType["path"] = "a.py";
    CHECK(!fixture.call("sync.write", badType).ok());
    CHECK(!fs::exists(fixture.root / "escape.py"));

    // 指纹不符：不替换，也不留下半成品
    auto wrongHash    = chunk;
    wrongHash["path"] = "a.py";
    CHECK(!fixture.call("sync.write", wrongHash).ok());
    CHECK(!fs::exists(fixture.behavior("p") / "a.py"));
    CHECK(!fs::exists(fixture.behavior("p") / "a.py.nlpart"));

    // 分块必须按顺序
    auto outOfOrder      = chunk;
    outOfOrder["path"]   = "b.py";
    outOfOrder["offset"] = 1;
    outOfOrder["size"]   = 4;
    CHECK(!fixture.call("sync.write", outOfOrder).ok());

    CHECK(!fixture.call("sync.commit", {{"behavior_packs", {"../x"}}}).ok());
}

} // namespace

int main() {
    scanFindsPacks();
    moduleNames();
    fullSyncThenIncremental();
    phoneRejectsBadRequests();
    return nl::test::finish("mod_sync_tests");
}
