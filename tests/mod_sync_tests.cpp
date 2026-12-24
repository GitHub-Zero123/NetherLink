// nlk sync 与存档管理的两端逻辑：PC 侧扫描与差异（host::mod_sync），手机侧存储（agent::mod_store）。
// 手机侧方法与平台无关，这里直接在 PC 上调用，按 CLI 的顺序走完一次同步再核对结果。

#include "netherlink/agent/mod_store.hpp"
#include "netherlink/common/bytes.hpp"
#include "netherlink/common/file_tree.hpp"
#include "netherlink/agent/pc_link.hpp"
#include "netherlink/host/mod_sync.hpp"
#include "netherlink/link/transport_registry.hpp"
#include "daemon_harness.hpp"
#include "test_support.hpp"

#include <chrono>
#include <fstream>
#include <thread>

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;
using namespace std::chrono_literals;

constexpr const char* kBpUuid = "3a1f0c52-8d4e-4b9a-a1c3-5e7f9b2d4c61";
constexpr const char* kRpUuid = "5C3F2E74-AF60-4DBC-83E5-7A9B1D4F6E83"; // 大写：包名统一转小写
constexpr const char* kBp     = "3a1f0c528d4e4b9aa1c35e7f9b2d4c61";
constexpr const char* kRp     = "5c3f2e74af604dbc83e57a9b1d4f6e83";

void writeFile(const fs::path& file, const std::string& content) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << content;
}

std::string readFile(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string manifest(const char* uuid, const char* type) {
    return std::string(R"({"format_version":1,"header":{"name":"x","uuid":")") + uuid + R"("},"modules":[{"type":")" + type + R"("}]} // 注释)";
}

// 一台"手机"：真实的 PcLink，方法与上传通道来自 agent::mod_store，数据目录在临时目录里。
class StorePhone {
public:
    StorePhone(const nl::link::Endpoint& pc, const fs::path& files, const fs::path& external) {
        registry_    = std::make_unique<nl::link::TransportRegistry>(nl::link::makeDefaultTransportRegistry(io_.io()));
        auto methods = std::make_shared<nl::link::RpcMethodTable>();
        (*methods)["agent.status"] = [](const json&, const nl::link::RpcReply& reply) { reply(json::object()); };
        nl::agent::StoreOptions store;
        store.filesDir   = files;
        store.worldRoots = {external, files};
        store.gameState  = [this] { return game_; };
        nl::agent::PcLinkOptions options;
        options.acceptChannel = nl::agent::addStoreMethods(*methods, store);
        options.endpoints     = {pc};
        options.token         = "phone-token";
        options.deviceId      = "phone0000000000001";
        options.deviceName    = "Test Phone";
        options.minBackoff    = 100ms;
        link_ = nl::agent::PcLink::create(io_.io(), *registry_, options, methods);
        io_.call([this] {
            link_->start();
            return 0;
        });
    }

    ~StorePhone() {
        io_.call([this] {
            link_->stop();
            return 0;
        });
        io_.stop();
    }

    void setGame(json game) {
        io_.call([&] {
            game_ = std::move(game);
            return 0;
        });
    }

private:
    nl::test::IoThread                            io_;
    std::unique_ptr<nl::link::TransportRegistry> registry_;
    std::shared_ptr<nl::agent::PcLink>            link_;
    json                                          game_ = json::object();
};

struct Fixture {
    fs::path                    root;
    fs::path                    mod;
    fs::path                    phoneDir;
    fs::path                    external;
    nl::test::DaemonFixture     daemon;
    std::unique_ptr<StorePhone> phone;
    std::size_t                 pageBytes = nl::host::kManifestPageBytes; // sync.manifest 每页的预算

    Fixture() {
        root     = fs::temp_directory_path() / ("nl-sync-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        mod      = root / "MyMod";
        phoneDir = root / "files";
        external = root / "external";
        phone    = std::make_unique<StorePhone>(daemon.endpoint, phoneDir, external);
        CHECK(daemon.call("device.wait", {{"state", "device"}, {"timeout_ms", 5000}}).ok);
        writeFile(mod / "BP" / "manifest.json", manifest(kBpUuid, "data"));
        writeFile(mod / "BP" / "aScripts" / "__init__.py", "");
        writeFile(mod / "BP" / "aScripts" / "modMain.py", "def value():\n    return 1\n");
        writeFile(mod / "BP" / "entities" / "a.json", "{}");
        writeFile(mod / "BP" / "aScripts" / "modMain.pyc", "junk");
        writeFile(mod / "BP" / ".git" / "HEAD", "junk");
        writeFile(mod / "RP" / "manifest.json", manifest(kRpUuid, "resources"));
        writeFile(mod / "RP" / "textures" / "a.png", std::string(1500 * 1024, 'x')); // 远大于信用窗口，靠窗口归还推进
        for (int index = 0; index < 40; ++index) {                                     // 很多小文件：同一条流
            writeFile(mod / "RP" / "texts" / ("t" + std::to_string(index) + ".lang"), "k=v" + std::to_string(index));
        }
    }

    ~Fixture() {
        phone.reset();
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    // 经 daemon 调用手机方法（与 nlk 的路径相同）
    nl::Result<json> call(const std::string& method, const json& params) {
        const auto response = daemon.call("device.call", {{"method", method}, {"params", params}, {"timeout_ms", 10000}});
        if (!response.ok) {
            return response.failure.error;
        }
        return response.result;
    }

    struct Outcome {
        nl::host::SyncPlan plan;
        json               upload;
        json               committed;
        std::size_t        pages = 0; // sync.manifest 的页数
    };

    // 按 nlk sync 的顺序：清单（按页）→ 差异 → 一次上传 → 删除 → 提交
    Outcome sync(const std::string& world = "netherlink_test", nl::HashCache* cache = nullptr, const fs::path& dir = {}) {
        Outcome outcome;
        auto    packs = nl::host::scanModDir(dir.empty() ? mod : dir, cache);
        CHECK(packs.ok());
        auto request = nl::host::manifestRequest(packs.value(), world, pageBytes);
        json remote;
        for (bool more = true; more && outcome.pages < 1000; ++outcome.pages) {
            auto page = call("sync.manifest", request);
            CHECK(page.ok());
            auto merged = page.ok() ? nl::host::mergeManifestPage(remote, page.value(), request) : nl::Result<bool>(false);
            CHECK(merged.ok());
            more = merged.ok() && merged.value();
        }
        outcome.plan = nl::host::planSync(packs.value(), remote);
        json files   = json::array();
        for (std::size_t index = 0; index < outcome.plan.packs.size(); ++index) {
            const auto& pack = packs.value()[index];
            for (const auto& file : outcome.plan.packs[index].upload) {
                files.push_back({{"local", nl::pathToUtf8(nl::joinRelative(pack.dir, file.path))}, {"type", pack.type}, {"name", pack.name},
                                 {"path", file.path}, {"size", file.size}, {"hash", file.hash}});
            }
        }
        if (!files.empty()) {
            const auto uploaded = daemon.call("device.upload", {{"files", files}, {"timeout_ms", 20000}}, 30s);
            CHECK(uploaded.ok);
            outcome.upload = uploaded.ok ? uploaded.result : json();
        }
        for (std::size_t index = 0; index < outcome.plan.packs.size(); ++index) {
            const auto& pack = packs.value()[index];
            if (!outcome.plan.packs[index].remove.empty()) {
                CHECK(call("sync.delete", {{"type", pack.type}, {"name", pack.name}, {"paths", outcome.plan.packs[index].remove}}).ok());
            }
        }
        auto committed = call("sync.commit", nl::host::activePacks(packs.value(), world));
        CHECK(committed.ok());
        outcome.committed = committed.ok() ? committed.value() : json();
        return outcome;
    }

    fs::path behavior(const std::string& name) const { return phoneDir / "games" / "com.netease" / "behavior_packs" / name; }
    fs::path resource(const std::string& name) const { return phoneDir / "games" / "com.netease" / "resource_packs" / name; }
    json     worldConfig(const std::string& id) const { return json::parse(readFile(phoneDir / "nl" / "worlds" / (id + ".json"))); }
};

void scanFindsPacks() {
    Fixture fixture;
    auto    packs = nl::host::scanModDir(fixture.mod);
    CHECK(packs.ok());
    CHECK(packs.value().size() == 2);
    CHECK(packs.value()[0].name == kBp && packs.value()[0].type == "behavior" && packs.value()[0].source == "BP");
    CHECK(packs.value()[1].name == kRp && packs.value()[1].type == "resource" && packs.value()[1].source == "RP");
    std::vector<std::string> paths;
    for (const auto& file : packs.value()[0].files) {
        paths.push_back(file.path);
    }
    // 不含 .pyc 与隐藏目录
    CHECK((paths == std::vector<std::string>{"aScripts/__init__.py", "aScripts/modMain.py", "entities/a.json", "manifest.json"}));

    // 直接指向一个包也可以
    auto single = nl::host::scanModDir(fixture.mod / "RP");
    CHECK(single.ok() && single.value().size() == 1 && single.value()[0].type == "resource");

    CHECK(!nl::host::scanModDir(fixture.root / "missing").ok());
    fs::create_directories(fixture.root / "empty");
    CHECK(!nl::host::scanModDir(fixture.root / "empty").ok());

    // 没有 uuid、两个包 uuid 相同：报错
    writeFile(fixture.root / "nouuid" / "manifest.json", R"({"modules":[{"type":"data"}]})");
    CHECK(!nl::host::scanModDir(fixture.root / "nouuid").ok());
    writeFile(fixture.root / "twins" / "a" / "manifest.json", manifest(kBpUuid, "data"));
    writeFile(fixture.root / "twins" / "b" / "manifest.json", manifest(kBpUuid, "data"));
    CHECK(!nl::host::scanModDir(fixture.root / "twins").ok());
}

void moduleNames() {
    CHECK(nl::host::pythonModuleName("aScripts/modMain.py") == "aScripts.modMain");
    CHECK(nl::host::pythonModuleName("aScripts/__init__.py") == "aScripts");
    CHECK(nl::host::pythonModuleName("a/b/c.py") == "a.b.c");
    CHECK(nl::host::pythonModuleName("a/b.json").empty());
}

void fullSyncThenIncremental() {
    Fixture    fixture;
    const auto first = fixture.sync();
    CHECK(first.plan.uploadFiles == 46);
    CHECK(first.plan.packs[0].added && first.plan.packs[1].added);
    CHECK(first.plan.reload == "addons"); // 新包要重进存档
    CHECK(first.upload.value("completed", 0) == 46); // 46 个文件、约 1.5 MB 一条流发完
    // 1.5 MB 的 'x' 压缩后只剩很小：确认确实走了 zstd
    CHECK(first.upload.value("codec", "") == "zstd" && first.upload.value("wire_bytes", std::uint64_t{0}) < 100 * 1024);
    CHECK(readFile(fixture.behavior(kBp) / "aScripts" / "modMain.py") == "def value():\n    return 1\n");
    CHECK(fs::file_size(fixture.resource(kRp) / "textures" / "a.png") == 1500 * 1024);
    CHECK(!fs::exists(fixture.behavior(kBp) / "aScripts" / "modMain.pyc"));
    const auto config = fixture.worldConfig("netherlink_test");
    CHECK(config["behavior_packs"] == json::array({kBp}));
    CHECK(config["resource_packs"] == json::array({kRp}));

    // 没有变化
    const auto again = fixture.sync();
    CHECK(again.plan.uploadFiles == 0 && again.plan.removeFiles == 0 && !again.plan.activeChanged);
    CHECK(again.plan.reload == "none");
    CHECK(again.upload.is_null()); // 没有要传的文件：不打开上传通道

    // 只改 .py：精确热更这个模块
    writeFile(fixture.mod / "BP" / "aScripts" / "modMain.py", "def value():\n    return 2\n");
    const auto python = fixture.sync();
    CHECK(python.plan.uploadFiles == 1);
    CHECK(python.plan.reload == "python");
    CHECK(python.plan.pythonModules == std::vector<std::string>{"aScripts.modMain"});
    CHECK(readFile(fixture.behavior(kBp) / "aScripts" / "modMain.py") == "def value():\n    return 2\n");

    // 删文件、改资源：重进存档
    fs::remove(fixture.mod / "BP" / "entities" / "a.json");
    writeFile(fixture.mod / "RP" / "textures" / "a.png", "small");
    const auto mixed = fixture.sync();
    CHECK(mixed.plan.removeFiles == 1 && mixed.plan.uploadFiles == 1);
    CHECK(mixed.plan.reload == "addons");
    CHECK(!fs::exists(fixture.behavior(kBp) / "entities")); // 变空的目录一起删掉
    CHECK(readFile(fixture.resource(kRp) / "textures" / "a.png") == "small");

    // 本地删掉整个包：这个存档不再启用它，也没有别的存档用它，手机上的包目录一起删除
    fs::remove_all(fixture.mod / "RP");
    const auto dropped = fixture.sync();
    CHECK(dropped.plan.removedPacks.size() == 1 && dropped.plan.activeChanged && dropped.plan.reload == "addons");
    CHECK(dropped.committed["removed"].size() == 1);
    CHECK(!fs::exists(fixture.resource(kRp)));
    CHECK(fs::exists(fixture.behavior(kBp)));
}

// 清单分页：文件多时 sync.manifest 的一次回复超过单个 mux 帧（1 MiB）发不出去，nlk 按页取再合并
void manifestPages() {
    Fixture fixture;
    for (int index = 0; index < 60; ++index) {
        writeFile(fixture.mod / "BP" / "scripts" / ("m" + std::to_string(index) + ".py"), "x = " + std::to_string(index) + "\n");
    }
    fixture.pageBytes = 600; // 每页只放几条：两个包都跨页
    const auto first  = fixture.sync();
    CHECK(first.plan.uploadFiles == 106 && first.pages == 1); // 手机上还没有文件：清单是空的
    const auto again = fixture.sync(); // 分页取回的清单完整：没有多传，也没有误删
    CHECK(again.plan.uploadFiles == 0 && again.plan.removeFiles == 0 && again.plan.reload == "none");
    CHECK(again.pages > 10);

    // 不带 page_bytes（旧版 nlk 的请求）：一次返回全部，没有 next
    auto packs = nl::host::scanModDir(fixture.mod);
    CHECK(packs.ok());
    auto whole = fixture.call("sync.manifest", nl::host::manifestRequest(packs.value(), "netherlink_test", 0));
    CHECK(whole.ok() && !whole.value().contains("next") && whole.value()["packs"].size() == 2);

    // 分页：每页的文件条目不超过预算（每页至少一条），合并后与一次返回的相同
    auto        request = nl::host::manifestRequest(packs.value(), "netherlink_test", 600);
    json        merged;
    std::size_t pages = 0;
    for (bool more = true; more && pages < 1000; ++pages) {
        auto page = fixture.call("sync.manifest", request);
        CHECK(page.ok());
        if (!page.ok()) {
            break;
        }
        std::size_t bytes = 0;
        std::size_t files = 0;
        for (const auto& pack : page.value()["packs"]) {
            for (const auto& file : pack["files"]) {
                bytes += file.dump().size() + 1;
                ++files;
            }
        }
        CHECK(files == 1 || (files > 1 && bytes <= 600));
        auto next = nl::host::mergeManifestPage(merged, page.value(), request);
        CHECK(next.ok());
        more = next.ok() && next.value();
    }
    CHECK(pages == again.pages);
    CHECK(merged["packs"] == whole.value()["packs"]);
    CHECK(merged["active"] == whole.value()["active"]);
    CHECK(!request.contains("cursor"));

    // 后面的页从第一页的扫描结果里取；结果已经丢掉时（例如 agent 重启）按 cursor 重新扫描，内容相同
    auto pageOne = nl::host::manifestRequest(packs.value(), "netherlink_test", 600);
    auto one     = fixture.call("sync.manifest", pageOne);
    CHECK(one.ok() && one.value().contains("next"));
    auto pageTwo      = pageOne;
    pageTwo["cursor"] = one.ok() ? one.value()["next"] : json();
    auto cached       = fixture.call("sync.manifest", pageTwo);
    CHECK(fixture.call("sync.manifest", nl::host::manifestRequest(packs.value(), "netherlink_test", 0)).ok()); // 换了请求
    auto rescanned = fixture.call("sync.manifest", pageTwo);
    CHECK(cached.ok() && rescanned.ok() && cached.value()["packs"] == rescanned.value()["packs"]);
    CHECK(cached.ok() && rescanned.ok() && cached.value()["next"] == rescanned.value()["next"]);

    // 旧版 agent 不认识分页参数：第一页就是全部，合并后直接结束
    auto oldAgent = nl::host::manifestRequest(packs.value(), "netherlink_test");
    json single;
    auto done = nl::host::mergeManifestPage(single, whole.value(), oldAgent);
    CHECK(done.ok() && !done.value() && single == whole.value() && !oldAgent.contains("cursor"));

    // next 没有前进：报错，不会一直请求下去
    json stuck = whole.value();
    stuck["next"] = {{"pack", 0}, {"after", "a"}};
    json repeat{{"cursor", stuck["next"]}};
    json ignored;
    CHECK(!nl::host::mergeManifestPage(ignored, stuck, repeat).ok());
}

void packsBelongToWorlds() {
    Fixture fixture;
    CHECK(fixture.call("world.create", {{"id", "titan"}, {"type", "infinite"}, {"game_mode", "survival"}, {"keep_inventory", false}}).ok());
    fixture.sync("titan");
    // 同一个 Mod 只启用在 titan 上；默认存档没有包
    CHECK(fixture.worldConfig("titan")["behavior_packs"] == json::array({kBp}));
    CHECK(fixture.worldConfig("titan")["type"] == "infinite");
    CHECK(fixture.worldConfig("titan")["keep_inventory"] == false);
    const auto list = fixture.call("world.list", json::object());
    CHECK(list.ok());
    bool sawTitan = false;
    for (const auto& world : list.value()["worlds"]) {
        if (world["id"] == "titan") {
            sawTitan = true;
            CHECK(world["configured"] == true && world["created"] == false);
            CHECK(world["size_bytes"] == 0 && !world.contains("last_played"));
        }
        if (world["id"] == "netherlink_test") {
            CHECK(world["behavior_packs"].empty());
        }
    }
    CHECK(sawTitan);

    // 另一个存档也启用同一个行为包；删掉 titan 时包还在用，不删
    fixture.sync("other", nullptr, fixture.mod / "BP");
    writeFile(fixture.external / "minecraftWorlds" / "titan" / "level.dat", "x");
    writeFile(fixture.external / "minecraftWorlds" / "titan" / "db" / "000001.ldb", "world data");
    // 结果要先存下来：范围 for 里临时对象的成员引用活不过这一行。
    const auto measured = fixture.call("world.list", json::object());
    for (const auto& world : measured.value()["worlds"]) {
        if (world["id"] == "titan") {
            CHECK(world["size_bytes"] == 11); // 子目录里的文件也算
            const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
            CHECK(std::abs(world["last_played"].get<long long>() - now) < 60000);
        }
    }
    fixture.phone->setGame({{"phase", "in_world"}, {"world_id", "titan"}});
    CHECK(!fixture.call("world.remove", {{"id", "titan"}}).ok()); // 正在使用
    CHECK(!fixture.call("world.reset", {{"id", "titan"}}).ok());
    fixture.phone->setGame({{"phase", "exited"}, {"world_id", "titan"}});
    CHECK(fixture.call("world.reset", {{"id", "titan"}}).ok());
    CHECK(!fs::exists(fixture.external / "minecraftWorlds" / "titan"));
    CHECK(fs::exists(fixture.phoneDir / "nl" / "worlds" / "titan.json")); // reset 保留配置
    const auto removed = fixture.call("world.remove", {{"id", "titan"}});
    CHECK(removed.ok());
    CHECK(removed.value()["removed_packs"].size() == 1); // 资源包只有 titan 用
    CHECK(!fs::exists(fixture.resource(kRp)));
    CHECK(fs::exists(fixture.behavior(kBp)));            // other 还在用
    CHECK(!fs::exists(fixture.phoneDir / "nl" / "worlds" / "titan.json"));

    CHECK(!fixture.call("world.create", {{"id", "other"}}).ok());           // 已存在
    CHECK(!fixture.call("world.create", {{"id", "../x"}}).ok());            // 非法 id
    CHECK(!fixture.call("world.create", {{"id", "y"}, {"type", "cube"}}).ok());
    CHECK(!fixture.call("world.remove", {{"id", "never"}}).ok());
}

void cacheForgetsDeletedFiles() {
    Fixture       fixture;
    nl::HashCache cache;
    auto          packs = nl::host::scanModDir(fixture.mod, &cache);
    CHECK(packs.ok() && cache.misses() == 46 && cache.hits() == 0);
    const auto entries = cache.size();
    auto       again   = nl::host::scanModDir(fixture.mod, &cache);
    CHECK(again.ok() && cache.hits() == 46); // 第二次全部命中，不读文件

    // 删除文件、删除整个目录：缓存条目一起消失，不会留下过期指纹
    fs::remove(fixture.mod / "BP" / "entities" / "a.json");
    fs::remove_all(fixture.mod / "RP" / "texts");
    auto afterDelete = nl::host::scanModDir(fixture.mod, &cache);
    CHECK(afterDelete.ok());
    CHECK(cache.size() == entries - 41);

    // 同名文件重新出现：大小或修改时间不同，重新读取
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    writeFile(fixture.mod / "BP" / "entities" / "a.json", "{\"v\":2}");
    const auto misses = cache.misses();
    auto       back   = nl::host::scanModDir(fixture.mod, &cache);
    CHECK(back.ok() && cache.misses() == misses + 1);

    // 存盘再读回
    const auto file = fixture.root / "cache.txt";
    CHECK(cache.save(file));
    nl::HashCache loaded;
    loaded.load(file);
    CHECK(loaded.size() == cache.size());

    // 手机侧：包被回收后，缓存里这个包的条目也清掉（下次同名包重新同步时不会误判为没变）
    fixture.sync();
    fs::remove_all(fixture.mod / "RP");
    fixture.sync();
    nl::HashCache device;
    device.load(fixture.phoneDir / "nl" / "sync" / "hashes.txt");
    auto prefix = nl::pathToUtf8(fixture.resource(kRp));
    CHECK(device.size() > 0);
    std::ifstream in(fixture.phoneDir / "nl" / "sync" / "hashes.txt");
    std::string   line;
    bool          stale = false;
    while (std::getline(in, line)) {
        stale = stale || line.find(prefix) != std::string::npos;
    }
    CHECK(!stale);
}

void phoneRejectsBadUploads() {
    Fixture    fixture;
    const auto upload = [&](const json& file) {
        return fixture.daemon.call("device.upload", {{"files", json::array({file})}, {"timeout_ms", 10000}}, 20s);
    };
    writeFile(fixture.root / "local.py", "abc");
    const auto local = nl::pathToUtf8(fixture.root / "local.py");
    const json good{{"local", local}, {"type", "behavior"}, {"name", "p"}, {"path", "a.py"}, {"size", 3},
                    {"hash", [] { nl::ContentHasher h; h.update(nl::asBytes("abc")); return h.hex(); }()}};
    const auto zstd = upload(good); // 默认 zstd
    CHECK(zstd.ok && zstd.result.value("codec", "") == "zstd");
    CHECK(readFile(fixture.behavior("p") / "a.py") == "abc");
    auto plainFile    = good;
    plainFile["path"] = "plain.py";
    const auto plain  = fixture.daemon.call("device.upload", {{"files", json::array({plainFile})}, {"codec", "none"}, {"timeout_ms", 10000}}, 20s);
    CHECK(plain.ok && plain.result.value("codec", "") == "none" && plain.result.value("wire_bytes", 0) > 3);
    CHECK(readFile(fixture.behavior("p") / "plain.py") == "abc");
    CHECK(!fixture.daemon.call("device.upload", {{"files", json::array({plainFile})}, {"codec", "lzma"}}).ok);

    for (const auto* path : {"../escape.py", "/abs.py", "a/../../b", "a\\b", "c:x", ""}) {
        auto file    = good;
        file["path"] = path;
        const auto rejected = upload(file);
        CHECK(!rejected.ok && rejected.failure.error.code == nl::ErrorCode::invalid_argument);
    }
    auto badName    = good;
    badName["name"] = "..";
    CHECK(!upload(badName).ok);
    auto badType    = good;
    badType["type"] = "world";
    CHECK(!upload(badType).ok);
    CHECK(!fs::exists(fixture.root / "escape.py"));

    // 指纹不符：不替换原文件，也不留下半成品
    auto wrongHash    = good;
    wrongHash["hash"] = "0000000000000000";
    const auto mismatch = upload(wrongHash);
    CHECK(!mismatch.ok && mismatch.failure.error.code == nl::ErrorCode::protocol_error);
    CHECK(readFile(fixture.behavior("p") / "a.py") == "abc");
    CHECK(!fs::exists(fixture.behavior("p") / "a.py.nlpart"));

    // 本地文件比声明的短（同步过程中被改了）：PC 侧放弃，手机侧丢掉半成品
    auto shorter    = good;
    shorter["path"] = "b.py";
    shorter["size"] = 10;
    CHECK(!upload(shorter).ok);
    CHECK(!fs::exists(fixture.behavior("p") / "b.py"));
    CHECK(!fs::exists(fixture.behavior("p") / "b.py.nlpart"));

    // 失败之后链路照常可用
    CHECK(upload(good).ok);

    // 只上传、没有提交（例如 nlk 在 sync.commit 之前被中断）的包也已登记，下次提交时没有存档启用它就回收
    CHECK(fs::exists(fixture.behavior("p")));
    const auto next = fixture.sync();
    bool       collected = false;
    for (const auto& pack : next.committed["removed"]) {
        collected = collected || pack.value("name", "") == "p";
    }
    CHECK(collected);
    CHECK(!fs::exists(fixture.behavior("p")));
    CHECK(!fixture.call("sync.commit", {{"behavior_packs", {"../x"}}}).ok());
    CHECK(!fixture.call("sync.commit", {{"world", "../w"}}).ok());
}

void multipleModDirs() {
    Fixture fixture;
    const auto other = fixture.root / "OtherMod";
    writeFile(other / "manifest.json", manifest("11111111-2222-3333-4444-555555555555", "data"));
    writeFile(other / "otherScripts" / "modMain.py", "x = 1\n");
    auto packs = nl::host::scanModDirs({fixture.mod, other, fixture.mod / ".." / "MyMod"}); // 同一目录给两次只算一次
    CHECK(packs.ok() && packs.value().size() == 3);
    CHECK(packs.value()[2].name == "11111111222233334444555555555555" && packs.value()[2].source == "OtherMod");

    // 两个目录里有同一个 uuid 的包：报错
    const auto twin = fixture.root / "Twin";
    writeFile(twin / "manifest.json", manifest(kBpUuid, "data"));
    const auto clash = nl::host::scanModDirs({fixture.mod, twin});
    CHECK(!clash.ok() && clash.error().message.find(kBpUuid) != std::string::npos);
    CHECK(!nl::host::scanModDirs({}).ok());

    // 多目录一起同步：这个存档启用两个 Mod 的全部包
    auto remote = fixture.call("sync.manifest", nl::host::manifestRequest(packs.value(), "multi"));
    CHECK(remote.ok());
    CHECK(fixture.call("sync.commit", nl::host::activePacks(packs.value(), "multi")).ok());
    const auto config = fixture.worldConfig("multi");
    CHECK(config["behavior_packs"].size() == 2 && config["resource_packs"].size() == 1);
}

void configureWorlds() {
    Fixture fixture;
    // 没有配置：创建
    auto first = fixture.call("world.configure", {{"id", "MC_DEV_WORLD"}, {"name", "Dev"}, {"type", "infinite"}, {"game_mode", "survival"},
                                                  {"cheats", false}, {"seed", "42"}});
    CHECK(first.ok() && first.value()["created"] == true);
    CHECK(fixture.worldConfig("MC_DEV_WORLD")["type"] == "infinite" && fixture.worldConfig("MC_DEV_WORLD")["cheats"] == false);
    // 已启用的包保留，只改给出的选项
    fixture.sync("MC_DEV_WORLD");
    auto second = fixture.call("world.configure", {{"id", "MC_DEV_WORLD"}, {"game_mode", "creative"}});
    CHECK(second.ok() && second.value()["created"] == false);
    const auto config = fixture.worldConfig("MC_DEV_WORLD");
    CHECK(config["game_mode"] == "creative" && config["type"] == "infinite" && config["seed"] == "42" && config["name"] == "Dev");
    CHECK(config["behavior_packs"] == json::array({kBp}));
    CHECK(!fixture.call("world.configure", {{"id", "bad id"}}).ok());
    CHECK(!fixture.call("world.configure", {{"id", "x"}, {"type", "cube"}}).ok());
}

void fetchFromOutbox() {
    Fixture    fixture;
    const auto outbox = fixture.phoneDir / "nl" / "outbox";
    std::string image(300 * 1024, '\0');
    for (std::size_t index = 0; index < image.size(); ++index) {
        image[index] = static_cast<char>(index * 31 % 251); // 大于一帧，要靠信用推进
    }
    writeFile(outbox / "shot-1.png", image);
    const auto out     = fixture.root / "pc" / "shots" / "a.png";
    const auto fetched = fixture.daemon.call("device.fetch", {{"name", "shot-1.png"}, {"out", nl::pathToUtf8(out)}, {"timeout_ms", 10000}}, 20s);
    CHECK(fetched.ok);
    CHECK(fetched.ok && fetched.result.value("bytes", 0) == 300 * 1024);
    CHECK(readFile(out) == image);
    CHECK(!fs::exists(outbox / "shot-1.png"));   // 取完即删
    CHECK(!fs::exists(fixture.root / "pc" / "shots" / "a.png.part"));

    // 不存在、带路径、相对 out：都失败，不留下文件
    const auto missing = fixture.daemon.call("device.fetch", {{"name", "nope.png"}, {"out", nl::pathToUtf8(fixture.root / "b.png")}}, 20s);
    CHECK(!missing.ok && missing.failure.error.code == nl::ErrorCode::invalid_argument);
    CHECK(!fs::exists(fixture.root / "b.png") && !fs::exists(fixture.root / "b.png.part"));
    writeFile(fixture.phoneDir / "nl" / "secret.txt", "x");
    CHECK(!fixture.daemon.call("device.fetch", {{"name", "../secret.txt"}, {"out", nl::pathToUtf8(fixture.root / "c.txt")}}, 20s).ok);
    CHECK(!fs::exists(fixture.root / "c.txt"));
    CHECK(!fixture.daemon.call("device.fetch", {{"name", "x"}, {"out", "relative.png"}}, 20s).ok);

    // 之后同一条链路上照常可用
    writeFile(outbox / "shot-2.jpg", "jpeg");
    CHECK(fixture.daemon.call("device.fetch", {{"name", "shot-2.jpg"}, {"out", nl::pathToUtf8(fixture.root / "d.jpg")}}, 20s).ok);
    CHECK(readFile(fixture.root / "d.jpg") == "jpeg");
}

} // namespace

int main() {
    scanFindsPacks();
    moduleNames();
    fullSyncThenIncremental();
    manifestPages();
    packsBelongToWorlds();
    cacheForgetsDeletedFiles();
    phoneRejectsBadUploads();
    fetchFromOutbox();
    multipleModDirs();
    configureWorlds();
    return nl::test::finish("mod_sync_tests");
}
