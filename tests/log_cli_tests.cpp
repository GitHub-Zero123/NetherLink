#include "daemon_harness.hpp"
#include "netherlink/agent/pc_link.hpp"
#include "netherlink/cli/app.hpp"
#include "test_support.hpp"

#include <sstream>

namespace {
using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

void testLogs() {
    nl::test::DaemonFixture daemon(NETHERLINK_VERSION);
    nl::test::IoThread io;
    auto registry = nl::link::makeDefaultTransportRegistry(io.io());
    auto methods = std::make_shared<nl::link::RpcMethodTable>();
    (*methods)["agent.status"] = [](const json&, const nl::link::RpcReply& reply) { reply(json::object()); };
    (*methods)["logs"] = [](const json& params, const nl::link::RpcReply& reply) {
        const auto after = params.value("after", 0);
        const auto end = std::min(55, after + params.value("limit", 200));
        json lines = json::array();
        for (int seq = after + 1; seq <= end; ++seq) {
            std::string text = "noise " + std::to_string(seq);
            if (seq == 2) text = "Error: ignore";
            if (seq == 5) text = "Error: 保留";
            if (seq == 54) text = std::string(9000, 'x');
            if (seq == 55) text = std::string(50, '\n');
            lines.push_back({{"seq", seq}, {"text", text}});
        }
        reply(json{{"lines", lines}, {"next", end}, {"last_seq", 55}, {"connected", true}});
    };
    nl::agent::PcLinkOptions options;
    options.endpoints = {daemon.endpoint};
    options.token = "phone-token";
    options.deviceId = "phone0000000000001";
    options.deviceName = "Test Phone";
    auto link = nl::agent::PcLink::create(io.io(), registry, options, methods);
    io.call([&] { link->start(); return 0; });
    CHECK(daemon.call("device.wait", {{"state", "device"}, {"timeout_ms", 5000}}).ok);

    const nl::cli::Environment env{[&](std::string_view name) -> std::optional<std::string> {
        const auto path = daemon.home.u8string();
        return name == "NLK_HOME" ? std::optional(std::string(path.begin(), path.end())) : std::nullopt;
    }};
    const auto run = [&](std::vector<std::string> args, int expected = 0) {
        args.insert(args.begin(), {"logs", "--json"});
        std::ostringstream out, err;
        CHECK(nl::cli::run(args, out, err, env) == expected);
        CHECK(err.str().empty());
        return json::parse(out.str());
    };
    const auto filtered = run({"--grep", "Error", "--regex", "^Err", "--exclude", "ignore|debug"})["data"];
    CHECK(filtered["scanned"] == 55 && filtered["count"] == 1 && filtered["next"] == 55);
    CHECK(filtered["mode"] == "inline" && filtered["lines"][0]["seq"] == 5);
    CHECK(run({"--regex", "nothing"})["data"]["lines"].empty());
    CHECK(run({"--exclude", "("}, 2)["error"]["code"] == "invalid_argument");
    CHECK(run({"--mode", "inline"})["data"]["lines"].size() == 55);
    CHECK(run({"--limit", "50"})["data"]["mode"] == "inline");
    CHECK(run({"--limit", "51"})["data"]["mode"] == "file");
    CHECK(run({"--since", "54"})["data"]["mode"] == "file");
    CHECK(run({"--since", "53", "--limit", "1"})["data"]["mode"] == "file");
    const auto large = run({})["data"];
    CHECK(large["mode"] == "file" && large["count"] == 55 && !large.contains("lines"));
    CHECK(large.dump().size() < 1024);
    if (large.contains("file")) {
        const auto filename = large["file"].get<std::string>();
        const auto path = fs::path(std::u8string(filename.begin(), filename.end()));
        CHECK(fs::file_size(path) == large["bytes"].get<std::uintmax_t>());
        std::ifstream file(path);
        std::string line;
        int count = 0;
        while (std::getline(file, line)) {
            ++count;
            CHECK(json::parse(line)["seq"] == count);
        }
        CHECK(count == 55);
        file.close();
        const auto unrelated = path.parent_path() / "my-log.jsonl";
        std::ofstream(unrelated) << "keep";
        fs::last_write_time(path, fs::file_time_type::clock::now() - 25h);
        fs::last_write_time(unrelated, fs::file_time_type::clock::now() - 25h);
        CHECK(run({"--mode", "file", "--limit", "1"})["data"]["count"] == 1);
        CHECK(!fs::exists(path) && fs::exists(unrelated));
    }
    const auto match = run({"--since", "0", "--wait-for", "Error", "--exclude", "ignore"})["data"];
    CHECK(match["matched"] == true && match["line"]["seq"] == 5);
    const auto timeout = run({"--since", "0", "--wait-for", "absent", "--regex", "Error", "--timeout", "0.4"}, 5);
    CHECK(timeout["data"]["next"] == 55 && timeout["data"]["recent"].size() == 2);
    const auto longWait = run({"--since", "53", "--wait-for", "xxx"})["data"];
    CHECK(longWait["mode"] == "file" && !longWait.contains("line") && longWait["next"] == 54);
    const auto longTimeout = run({"--since", "0", "--wait-for", "absent", "--timeout", "0.4"}, 5);
    CHECK(longTimeout["data"]["mode"] == "file" && !longTimeout["data"].contains("recent"));
    CHECK(longTimeout["error"]["code"] == "timeout" && longTimeout["data"]["next"] == 55);

    std::ostringstream out, err;
    CHECK(nl::cli::run(std::vector<std::string>{"logs"}, out, err, env) == 0);
    CHECK(out.str().find(".jsonl") != std::string::npos && out.str().size() < 1024);
    // 缓存路径被占用时必须明确报错，不能回退为倾倒大段日志。
    const auto cache = daemon.home / "cache" / "logs";
    fs::rename(cache, daemon.home / "previous-logs");
    std::ofstream(cache) << "occupied";
    const auto failure = run({}, 1);
    CHECK(failure["error"]["code"] == "internal_error" && failure.dump().size() < 1024);
    CHECK(run({"--limit", "1"})["data"]["mode"] == "inline");
    io.call([&] { link->stop(); return 0; });
    io.stop();
}

// 一次删多个存档：逐个发给手机，失败的不影响其他。
void testRemoveWorlds() {
    nl::test::DaemonFixture daemon(NETHERLINK_VERSION);
    nl::test::IoThread io;
    auto registry = nl::link::makeDefaultTransportRegistry(io.io());
    auto methods = std::make_shared<nl::link::RpcMethodTable>();
    std::vector<std::string> removed;
    (*methods)["agent.status"] = [](const json&, const nl::link::RpcReply& reply) { reply(json::object()); };
    (*methods)["world.remove"] = [&removed](const json& params, const nl::link::RpcReply& reply) {
        const auto id = params.value("id", "");
        if (id == "busy") {
            reply(nl::makeError(nl::ErrorCode::game_world_not_ready, "The game is using world busy"));
            return;
        }
        removed.push_back(id);
        reply(json{{"id", id}, {"removed_paths", json::array()}, {"removed_packs", json::array()}});
    };
    nl::agent::PcLinkOptions options;
    options.endpoints = {daemon.endpoint};
    options.token = "phone-token";
    options.deviceId = "phone0000000000001";
    options.deviceName = "Test Phone";
    auto link = nl::agent::PcLink::create(io.io(), registry, options, methods);
    io.call([&] { link->start(); return 0; });
    CHECK(daemon.call("device.wait", {{"state", "device"}, {"timeout_ms", 5000}}).ok);
    const nl::cli::Environment env{[&](std::string_view name) -> std::optional<std::string> {
        const auto path = daemon.home.u8string();
        return name == "NLK_HOME" ? std::optional(std::string(path.begin(), path.end())) : std::nullopt;
    }};
    const auto run = [&](std::vector<std::string> args, int expected) {
        args.insert(args.begin(), {"world", "--json"});
        std::ostringstream out, err;
        CHECK(nl::cli::run(args, out, err, env) == expected);
        return json::parse(out.str());
    };
    const auto all = run({"remove", "a", "b", "a"}, 0);
    CHECK(all["ok"] == true && all["data"]["results"].size() == 2); // 重复的 id 只删一次
    CHECK((removed == std::vector<std::string>{"a", "b"}));
    removed.clear();
    const auto partial = run({"remove", "busy", "c"}, 4);
    CHECK(partial["ok"] == false && (removed == std::vector<std::string>{"c"}));
    CHECK(partial["error"]["message"].get<std::string>().starts_with("1 of 2 worlds failed: busy"));
    CHECK(partial.dump().find("nlk stop && nlk world remove busy") != std::string::npos);
    CHECK(run({"create", "a", "b"}, 2)["error"]["code"] == "invalid_argument");
    io.call([&] { link->stop(); return 0; });
    io.stop();
}

// 同步打印的结果行也会出现在游戏日志里：只算一次。
void testEchoedResults() {
    nl::test::DaemonFixture daemon(NETHERLINK_VERSION);
    nl::test::IoThread io;
    auto registry = nl::link::makeDefaultTransportRegistry(io.io());
    auto methods = std::make_shared<nl::link::RpcMethodTable>();
    const std::string sync = R"([NL_TEST] {"case":"sync","ok":true})";
    (*methods)["agent.status"] = [](const json&, const nl::link::RpcReply& reply) { reply(json::object()); };
    (*methods)["game.exec"] = [&](const json&, const nl::link::RpcReply& reply) {
        reply(json{{"stdout", sync + "\n"}, {"exception", nullptr}, {"echoed", true}});
    };
    (*methods)["logs"] = [&](const json& params, const nl::link::RpcReply& reply) {
        json lines = json::array();
        if (!params.contains("tail")) {
            const std::vector<std::string> texts{sync, R"([NL_TEST] {"case":"later","ok":true})", R"([NL_TEST] {"done":true})"};
            for (std::size_t seq = params.value("after", std::size_t{0}); seq < texts.size(); ++seq) {
                lines.push_back({{"seq", seq + 1}, {"text", texts[seq]}});
            }
        }
        reply(json{{"lines", lines}, {"next", params.contains("tail") ? 0 : 3}, {"last_seq", params.contains("tail") ? 0 : 3},
                   {"connected", true}});
    };
    nl::agent::PcLinkOptions options;
    options.endpoints = {daemon.endpoint};
    options.token = "phone-token";
    options.deviceId = "phone0000000000001";
    options.deviceName = "Test Phone";
    auto link = nl::agent::PcLink::create(io.io(), registry, options, methods);
    io.call([&] { link->start(); return 0; });
    CHECK(daemon.call("device.wait", {{"state", "device"}, {"timeout_ms", 5000}}).ok);
    const nl::cli::Environment env{[&](std::string_view name) -> std::optional<std::string> {
        const auto path = daemon.home.u8string();
        return name == "NLK_HOME" ? std::optional(std::string(path.begin(), path.end())) : std::nullopt;
    }};
    std::ostringstream out, err;
    CHECK(nl::cli::run(std::vector<std::string>{"test", "--json", "-c", "x"}, out, err, env) == 0);
    const auto summary = json::parse(out.str())["data"]["summary"];
    CHECK(summary["passed"] == 2 && summary["failed"] == 0);
    io.call([&] { link->stop(); return 0; });
    io.stop();
}
} // namespace

int main() {
    testEchoedResults();
    testRemoveWorlds();
    testLogs();
    return nl::test::finish("log_cli_tests");
}
