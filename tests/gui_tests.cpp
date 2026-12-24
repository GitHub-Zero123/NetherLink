#include "feed.hpp"
#include "task.hpp"
#include "workspace.hpp"
#include "test_support.hpp"
#include "netherlink/host/local_machine.hpp"
#include <iostream>
#include <chrono>
namespace {
    using namespace nl::gui;
    void largeFeed() {
        auto start = std::chrono::steady_clock::now();
        Feed feed;
        for (int i = 0; i < 100000; i++) feed.append({"", i % 10 == 0 ? "ERROR" : "INFO", "CLI", std::to_string(i)});
        CHECK(feed.size() == 100000);
        CHECK(feed.errors() == 10000);
        RowPool     pool;
        std::size_t writes = 0;
        auto        bind   = [&](std::size_t, std::size_t i, bool changed, const Row* row) {
            if (row && changed) {
                ++writes;
                CHECK(row->text == std::to_string(i + feed.removed()));
            }
        };
        pool.update(feed, 0, 32, bind);
        CHECK(pool.capacity() == 41);
        CHECK(writes == 41);
        pool.update(feed, 0, 32, bind);
        CHECK(writes == 41);
        for (std::size_t i = 1; i <= 10000; ++i) pool.update(feed, i, 32, bind);
        CHECK(writes == 41 + 10000 - RowPool::buffer);
        const auto before = writes;
        pool.update(feed, 99000, 32, bind);
        CHECK(writes == before + 41);
        const auto first = feed.id(0), stable = feed.id(99000);
        feed.append({"", "INFO", "CLI", "100000"});
        CHECK(feed.indexOf(first) == feed.size());
        CHECK(feed.indexOf(stable) == 98999);
        CHECK(feed.size() == 100000);
        CHECK(feed.errors() == 9999);
        pool.update(feed, 98999, 32, bind);
        CHECK(writes == before + 41);
        feed.filter("99", "ERROR", "CLI");
        CHECK(feed.errors() == feed.size());
        CHECK(feed.filtered());
        CHECK(feed.indexOf(stable) < feed.size());
        CHECK(feed.indexOf(stable + 1) == feed.size());
        for (std::size_t i = 0; i < feed.size(); ++i)
            CHECK(feed.at(i).level == "ERROR" && feed.at(i).text.find("99") != std::string::npos);
        feed.clear();
        CHECK(feed.size() == 0);
        pool.update(feed, 0, 8, [](auto, auto, bool, const Row* row) { CHECK(!row); });
        CHECK(pool.capacity() == 17);
        feed.filter("", "", "");
        feed.append({"", "INFO", "", "<img src='x' />"});
        pool.update(feed, 0, 8, [](auto, auto, bool changed, const Row* row) {
            CHECK(changed && row && row->text == "<img src='x' />");
        });
        std::cout
            << "100k rows / 10k single-row scrolls: "
            << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()
            << " ms (model only), " << before << " bindings\n";
    }
    template <class F>
    bool rejects(F fn) {
        try {
            fn();
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    }
    void environments() {
        Workspace ws;
        ws.environments = {
            {"背包回归", "test", {{"C:/Mods/Shop", true}, {"D:/素材 包", true}, {"D:/disabled", false}}},
            {"empty", "second", {}}
        };
        ws.validate();
        auto commands = plan(*ws.current(), "check", "");
        CHECK(
            (commands == Args{"sync", "C:/Mods/Shop", "D:/素材 包", "--world", "test", "--reload", "auto", "--dry-run"})
        );
        CHECK(
            (plan(*ws.current(), "python", "test", "one, two")
             == Args{"reload", "python", "--module", "one", "--module", "two"})
        );
        CHECK(rejects([&] { plan(*ws.current(), "world", "second"); }));
        ws.reorder(0, 1);
        CHECK(ws.current()->name == "背包回归");
        CHECK(rejects([&] { plan(ws.environments.front(), "sync", ""); }));
        CHECK((plan(ws.environments.front(), "launch", "") == Args{"launch", "--world", "second", "--reuse"}));
        auto file = std::filesystem::temp_directory_path() / ("nlk-workspace-" + nl::host::randomHex(8) + ".json");
        save(file, ws);
        CHECK(Json(load(file)) == Json(ws));
        ws.environments.back().dirs.push_back({"C:/mods/shop/"});
        CHECK(rejects([&] { save(file, ws); }));
        CHECK(load(file).current()->dirs.size() == 3);
        std::filesystem::remove(file);
    }
    void reports() {
        CHECK(taskTitle({"sync", "C:/a", "--world", "w", "--reload", "auto"}) == "同步并重载");
        CHECK(taskTitle({"sync", "C:/a", "--reload", "none"}) == "同步 Mod");
        CHECK(taskTitle({"sync", "C:/a", "--reload", "auto", "--dry-run"}) == "检查同步差异");
        CHECK(taskTitle({"reload", "python"}) == "Python 热更");
        CHECK(quietCommand("logs") && !quietCommand("sync"));

        Json plan = {
            {"packs", {{{"source", "ShopBP"}, {"upload", {"scripts/a.py"}}, {"remove", Json::array()}}}},
            {"removed_packs", Json::array()},
            {"upload_files", 1},
            {"remove_files", 0}
        };
        CHECK(destructiveChanges(plan).empty());
        Json done      = plan;
        done["reload"] = {{"kind", "python"}, {"updated", {{{"module", "shop.a"}}}}, {"failed", Json::array()}};
        auto ok        = describe("sync", 0, {{"data", done}});
        CHECK(ok.state == Report::State::Done && !ok.open);
        CHECK(ok.summary == "上传 1 个文件 · Python 热更 1 个模块");

        done["reload"]["failed"] = {{{"module", "shop.b"}, {"message", "SyntaxError"}, {"traceback", "line 3"}}};
        auto broken              = describe("sync", 6, {{"data", done}});
        CHECK(broken.state == Report::State::Failed && broken.open);
        CHECK(broken.detail.find("line 3") != std::string::npos);

        plan["packs"][0]["remove"] = {"scripts/old.py"};
        plan["remove_files"]       = 1;
        plan["removed_packs"]      = {{{"type", "resource"}, {"name", "abc"}}};
        const auto removed         = destructiveChanges(plan);
        CHECK(removed.find("ShopBP/scripts/old.py") != std::string::npos);
        CHECK(removed.find("abc") != std::string::npos);

        auto thrown = describe(
            "exec",
            6,
            {{"data",
              {{"stdout", ""}, {"value", nullptr}, {"exception", {{"traceback", "Traceback\nValueError: x\n"}}}}}}
        );
        CHECK(thrown.state == Report::State::Failed && thrown.summary == "ValueError: x");

        auto offline = describe("launch", 3, {{"error", {{"message", "device offline"}, {"code", "device_offline"}}}});
        CHECK(offline.state == Report::State::Failed && offline.summary == "device offline" && offline.open);
        CHECK(describe("sync", 10, Json::object()).state == Report::State::Warn);
        // Fields can be null while the game is still loading; a summary must not throw.
        CHECK(describe("launch", 0, {{"data", {{"world_id", nullptr}}}}).summary == "已进入存档");
    }
} // namespace
int main() {
    reports();
    largeFeed();
    environments();
    return nl::test::finish("gui");
}
