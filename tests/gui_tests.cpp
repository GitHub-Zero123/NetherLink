#include "feed.hpp"
#include "log_text.hpp"
#include "ui_tree.hpp"
#include "task.hpp"
#include "watch.hpp"
#include <fstream>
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
    void testUiTree() {
        UiTree tree;
        auto   add = [&](const std::string& path, double x, double y, double w, double h) {
            UiControl control;
            control.path   = path;
            control.box    = {x, y, w, h};
            control.hasBox = true;
            return tree.add(std::move(control));
        };
        add("root", 0, 0, 100, 100);
        add("root/panel", 10, 10, 50, 50);
        add("root/panel/a", 12, 12, 10, 10);
        add("root/panel/a/b", 12, 12, 10, 10);
        add("root/panel/a/b/c", 13, 13, 2, 2);
        add("other/label", 80, 80, 5, 5); // a search result without its parents
        CHECK(tree.node(1).parent == 0 && tree.node(1).children == 1 && tree.node(1).control.name == "panel");
        CHECK(tree.node(5).parent == UiTree::none && tree.node(5).control.name == "other/label");
        // Deep levels start folded.
        CHECK(tree.rows().size() == 5);
        tree.reveal(4);
        CHECK(tree.rows().size() == 6 && tree.rowOf(4) == 4);
        tree.open(0, false);
        CHECK(tree.rows().size() == 2);
        // Folding survives the next read of the same screen.
        tree.clear();
        add("root", 0, 0, 100, 100);
        add("root/panel", 10, 10, 50, 50);
        CHECK(tree.rows().size() == 1);
        tree.openAll(true);
        CHECK(tree.rows().size() == 2);
        add("root/panel/a", 12, 12, 10, 10);
        add("root/panel/b", 12, 12, 10, 10);
        CHECK(tree.pick(1, 1) == 0 && tree.pick(40, 40) == 1);
        CHECK(tree.pick(15, 15) == 3); // equal boxes: the one drawn last
        CHECK(tree.pick(200, 1) == UiTree::none);
        CHECK(tree.find("root/panel/b") == 3 && tree.find("b") == UiTree::none);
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
#ifdef _WIN32
    const std::string shop = "C:/Mods/Shop", assets = "D:/素材 包", samePack = "C:/mods/shop/";
#else
    const std::string shop = "/Mods/Shop", assets = "/素材 包", samePack = "/mods/shop/";
#endif
    void environments() {
        Workspace ws;
        ws.environments = {
            {"背包回归", "test", {{shop, true}, {assets, true}, {"D:/disabled", false}}},
            {"empty", "second", {}}
        };
        ws.validate();
        auto commands = plan(*ws.current(), "check", "");
        CHECK(
            (commands == Args{"sync", shop, assets, "--world", "test", "--reload", "auto", "--dry-run"})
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
        ws.environments.back().dirs.push_back({samePack});
        CHECK(rejects([&] { save(file, ws); }));
        CHECK(load(file).current()->dirs.size() == 3);
        std::filesystem::remove(file);
    }
    void watching() {
        using namespace std::chrono_literals;
        using Wake           = DirectoryWatch::Wake;
        const auto directory = std::filesystem::temp_directory_path() / ("nlk-watch-" + nl::host::randomHex(8));
        std::filesystem::create_directories(directory);
        {
            DirectoryWatch watch(directory);
            CHECK(static_cast<bool>(watch));
            CHECK(watch.wait(50ms) == Wake::TimedOut);
            std::ofstream(directory / "daemon.json") << "{}";
            CHECK(watch.wait(2000ms) == Wake::Changed);
            watch.cancel();
            while (watch.wait(2000ms) == Wake::Changed) {}
            CHECK(watch.wait(std::nullopt) == Wake::Cancelled);
        }
        std::filesystem::remove_all(directory);
    }
    void reports() {
        CHECK(taskTitle({"sync", "C:/a", "--world", "w", "--reload", "auto"}) == "同步并重载");
        CHECK(taskTitle({"sync", "C:/a", "--reload", "none"}) == "同步 Mod");
        CHECK(taskTitle({"sync", "C:/a", "--reload", "auto", "--dry-run"}) == "检查同步差异");
        CHECK(taskTitle({"reload", "python"}) == "Python 热更");
        CHECK(quietCommand("logs") && !quietCommand("sync"));
        CHECK(taskTitle({"world", "remove", "--", "a"}) == "删除存档");
        const auto mixed = describe(
            "world",
            4,
            {{"error", {{"message", "1 of 2 worlds failed"}}},
             {"data",
              {{"action", "remove"},
               {"results",
                {{{"id", "a"}, {"ok", true}}, {{"id", "b"}, {"ok", false}, {"error", {{"message", "in use"}}}}}}}}}
        );
        CHECK(mixed.state == Report::State::Failed && mixed.summary == "已删除 1 个存档 · 1 个失败");
        CHECK(mixed.detail.find("in use") != std::string::npos);
        const auto single = describe(
            "world",
            0,
            {{"data", {{"action", "remove"}, {"id", "a"}, {"removed_packs", {{{"name", "p"}}}}}}}
        );
        CHECK(single.summary == "已删除存档 a · 回收 1 个包" && !single.open);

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
        auto pairing = describe("pair", 10, {{"data", {{"code", "123456"}, {"address", "192.168.1.2:47100"}}}});
        CHECK(pairing.open && pairing.summary.find("123456") != std::string::npos);
        // Fields can be null while the game is still loading; a summary must not throw.
        CHECK(describe("launch", 0, {{"data", {{"world_id", nullptr}}}}).summary == "已进入存档");
    }
    void logLines() {
        auto parts = splitLog("[ShopMod] UI registered: shop.main  ", false);
        CHECK(parts.tag == "ShopMod" && parts.head == "UI registered" && parts.tail == ": shop.main");
        parts = splitLog("[Shop] buy goods=12", false);
        CHECK(parts.head == "buy" && parts.tail == " goods=12");
        // An error message is what the reader is after, so none of it is dimmed.
        parts = splitLog("AssertionError: Expected 1, got 0", true);
        CHECK(parts.tag.empty() && parts.head == "AssertionError: Expected 1, got 0" && parts.tail.empty());
        parts = splitLog(R"([NL_TEST] {"case":"player_ready","ok":false})", false);
        CHECK(parts.head == "player_ready" && parts.tail == "  ok: false");
        CHECK(splitLog("[NL_TEST] {not json", false).head == "{not json");
        // Lines as the engine really writes them.
        parts = splitLog("[2026-12-24 01:17:04,888] [INFO][Engine] delete http job: x ", false);
        CHECK(parts.tag == "Engine" && parts.head == "delete http job" && parts.tail == ": x");
        parts = splitLog("[2026-12-24 01:17:04,888] [ERROR][Engine] Error dump: None", true);
        CHECK(parts.tag == "Engine" && parts.head == "Error dump: None");

        const auto frame = traceFrame("  File \"tests/inventory.py\", line 42, in check_reward\r");
        CHECK(frame && frame->path == "tests/inventory.py" && frame->line == 42 && frame->function == "check_reward");
        CHECK(!traceFrame("File \"a.py\", line x"));
        CHECK(!traceFrame("loading File \"a.py\", line 3"));

        ErrorGroups groups;
        Feed        feed;
        auto        add = [&](const std::string& level, const std::string& source, const std::string& text) {
            const bool cont = groups.continues(level, source, text);
            feed.append({"", level, source, text, cont});
            return cont;
        };
        CHECK(!add("ERROR", "server", "Traceback (most recent call last):"));
        CHECK(add("ERROR", "server", "  File \"a.py\", line 1, in f"));
        CHECK(add("ERROR", "server", "    boom()"));
        CHECK(add("ERROR", "server", "ValueError: x"));
        CHECK(!add("ERROR", "server", "another failure"));
        CHECK(add("ERROR", "server", "\tdetail"));
        CHECK(!add("ERROR", "client", "  from the other side"));
        CHECK(!add("INFO", "client", "  indented but harmless"));
        CHECK(!add("ERROR", "client", "  nothing above to belong to"));
        CHECK(feed.errors() == 4); // cards, not lines
        // The engine may announce the failure first and print the traceback under it.
        CHECK(!add("ERROR", "S1", "[INFO][Engine] [error] use http tick error "));
        CHECK(add("ERROR", "S1", "  Traceback (most recent call last):"));
        CHECK(add("ERROR", "S1", "    File \"a.py\", line 1, in f"));
        CHECK(add("ERROR", "S1", "AttributeError: x"));
        CHECK(!add("ERROR", "S1", "AttributeError: y"));
    }
} // namespace
int main() {
    logLines();
    reports();
    watching();
    largeFeed();
    testUiTree();
    environments();
    return nl::test::finish("gui");
}
