// 游戏会话状态机（agent::GameSessions）。用例逐条对应原 Java AgentController 的行为，下沉到 C++ 后行为不变。

#include "netherlink/agent/game_session.hpp"
#include "test_support.hpp"

#include <chrono>
#include <fstream>
#include <vector>

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;
using nl::agent::GameSessions;

struct Fixture {
    fs::path     dir;
    std::int64_t clock   = 1'000;
    int          changes = 0;
    int          tokens  = 0;

    Fixture() {
        dir = fs::temp_directory_path() / ("nl-session-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    }
    ~Fixture() {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }

    fs::path file() const { return dir / "agent" / "session.json"; }

    GameSessions make() {
        GameSessions sessions(file(), [this] { return clock; });
        sessions.setOnChanged([this] { ++changes; });
        return sessions;
    }

    std::function<std::string()> opener() {
        return [this] { return "token-" + std::to_string(++tokens); };
    }

    json saved() const {
        std::ifstream in(file(), std::ios::binary);
        return json::parse(in, nullptr, false);
    }
};

std::vector<std::string> stages(const json& snapshot) {
    std::vector<std::string> list;
    for (const auto& event : snapshot.value("events", json::array())) {
        list.push_back(event.value("stage", ""));
    }
    return list;
}

json launchResult(const std::string& id = "s-1", const std::string& world = "w1") {
    return {{"ok", true}, {"session", id}, {"session_dir", "/data/s/" + id}, {"world_id", world}, {"world_name", "World " + world},
            {"runtime_token", "launch-token"}};
}

void normalLifecycle() {
    Fixture fixture;
    auto    sessions = fixture.make();
    CHECK(sessions.snapshot()["phase"] == "none");
    CHECK(!sessions.live());

    sessions.launched(launchResult());
    auto snapshot = sessions.snapshot();
    CHECK(snapshot["phase"] == "launching");
    CHECK(snapshot["session"] == "s-1" && snapshot["world_id"] == "w1" && snapshot["dir"] == "/data/s/s-1");
    CHECK(snapshot["started_at"] == 1000);
    CHECK(stages(snapshot) == std::vector<std::string>{"launch_requested"});
    CHECK(!snapshot.contains("exit") && !snapshot.contains("stage"));
    CHECK(fixture.saved()["phase"] == "launching"); // 每次变化都保存

    fixture.clock = 2'000;
    const auto attached = sessions.attach("s-1", 4242, fixture.opener());
    CHECK(attached["token"] == "launch-token"); // 启动时的令牌，不重新生成
    CHECK(attached["replaced"] == "");
    CHECK(fixture.tokens == 0);
    snapshot = sessions.snapshot();
    CHECK(snapshot["phase"] == "loading" && snapshot["pid"] == 4242 && snapshot["attached_at"] == 2000 && snapshot["attaches"] == 1);

    sessions.gameEvent("s-1", "engine_ready", nullptr);
    sessions.gameEvent("s-1", "runtime_installed", {{"tick_source", "notify"}});
    sessions.gameEvent("s-1", "offline_world_entered", nullptr); // 有运行时：只留作证据，不改阶段
    CHECK(sessions.snapshot()["phase"] == "loading");
    CHECK(sessions.snapshot()["stage"] == "offline_world_entered");

    sessions.runtimeWorld(true, "w1");
    snapshot = sessions.snapshot();
    CHECK(snapshot["phase"] == "in_world" && snapshot["world_epoch"] == 1);
    sessions.runtimeWorld(true, "w1"); // 重复通知（重连补发）不再计数
    CHECK(sessions.snapshot()["world_epoch"] == 1);

    sessions.runtimeWorld(false, "");
    CHECK(sessions.snapshot()["phase"] == "loading");
    sessions.runtimeWorld(true, "w1");
    snapshot = sessions.snapshot();
    CHECK(snapshot["phase"] == "in_world" && snapshot["world_epoch"] == 2);
    CHECK((stages(snapshot) == std::vector<std::string>{"launch_requested", "game_attached", "engine_ready", "runtime_installed",
                                                         "offline_world_entered", "world_entered", "world_left", "world_entered"}));
    CHECK(snapshot["events"][5]["detail"]["level_id"] == "w1");
    CHECK(snapshot["events"][3]["detail"]["tick_source"] == "notify");

    // 其他会话的事件忽略
    sessions.gameEvent("other", "engine_ready", nullptr);
    CHECK(stages(sessions.snapshot()).size() == 8);
}

void withoutRuntime() {
    Fixture fixture;
    auto    sessions = fixture.make();
    sessions.launched(launchResult());
    sessions.attach("s-1", 1, fixture.opener());
    sessions.gameEvent("s-1", "offline_world_entered", nullptr); // 没有运行时：宿主的证据推进阶段
    CHECK(sessions.snapshot()["phase"] == "in_world" && sessions.snapshot()["world_epoch"] == 1);
    sessions.runtimeWorld(true, "w1"); // 同一次进入只计一次
    CHECK(sessions.snapshot()["world_epoch"] == 1);
}

void perFrameStagesAreNotRecorded() {
    Fixture fixture;
    auto    sessions = fixture.make();
    sessions.launched(launchResult());
    const auto before = fixture.saved().dump();
    const auto events = stages(sessions.snapshot()).size();
    sessions.gameEvent("s-1", "py_exec", nullptr);
    sessions.gameEvent("s-1", "screen", nullptr);
    CHECK(stages(sessions.snapshot()).size() == events);
    CHECK(sessions.snapshot()["stage"] == "screen"); // stage 仍然更新
    CHECK(fixture.saved().dump() == before);         // 但不写盘
}

void stopping() {
    {
        Fixture fixture;
        auto    sessions = fixture.make();
        CHECK(sessions.stop(false) == json({{"stopped", false}}));
        sessions.launched(launchResult());
        const auto stopped = sessions.stop(false); // 没有登记的游戏进程：立即结束
        CHECK(stopped["stopped"] == true && stopped["session"] == "s-1");
        const auto snapshot = sessions.snapshot();
        CHECK(snapshot["phase"] == "exited" && snapshot["exit"]["reason"] == "stopped" && snapshot["exit"]["message"] == "已停止");
        CHECK((stages(snapshot) == std::vector<std::string>{"launch_requested", "stop_requested", "exited"}));
    }
    {
        Fixture fixture;
        auto    sessions = fixture.make();
        sessions.launched(launchResult());
        sessions.attach("s-1", 7, fixture.opener());
        sessions.stop(true); // 等 binder 死亡
        CHECK(sessions.live());
        sessions.gameDied("s-1");
        CHECK(sessions.snapshot()["exit"]["reason"] == "stopped");
        sessions.stopFallback("s-1"); // 已经结束：兜底不再改
        CHECK((stages(sessions.snapshot()).back() == "exited"));
        CHECK(stages(sessions.snapshot()).size() == 4); // launch_requested, game_attached, stop_requested, exited
    }
    {
        Fixture fixture;
        auto    sessions = fixture.make();
        sessions.launched(launchResult());
        sessions.attach("s-1", 7, fixture.opener());
        sessions.stop(true);
        sessions.stopFallback("s-1"); // binder 没有死亡通知：兜底结束
        CHECK(sessions.snapshot()["exit"]["reason"] == "stopped");
    }
}

void dying() {
    Fixture fixture;
    auto    sessions = fixture.make();
    sessions.launched(launchResult());
    sessions.attach("s-1", 7, fixture.opener());
    fixture.clock = 5'000;
    sessions.gameDied("s-1");
    auto snapshot = sessions.snapshot();
    CHECK(snapshot["exit"]["reason"] == "died" && snapshot["exit"]["message"] == "游戏进程退出" && snapshot["exit"]["at"] == 5000);
    sessions.exitDetails("s-1", {{"system_reason", "low_memory"}, {"system_description", ""}, {"status", 0}, {"importance", 400},
                                 {"ignored", 1}});
    snapshot = sessions.snapshot();
    CHECK(snapshot["exit"]["system_reason"] == "low_memory" && snapshot["exit"]["importance"] == 400);
    CHECK(!snapshot["exit"].contains("ignored"));
    CHECK(snapshot["exit"]["reason"] == "died");
    sessions.gameDied("s-1"); // 重复通知
    CHECK(stages(sessions.snapshot()).size() == 3);
}

void launchWatchdog() {
    Fixture fixture;
    auto    sessions = fixture.make();
    sessions.launched(launchResult());
    sessions.launchCheck("s-1", true);
    CHECK(sessions.snapshot()["phase"] == "launching");
    CHECK(stages(sessions.snapshot()).back() == "launch_slow");
    sessions.launchCheck("other", false); // 其他会话
    CHECK(sessions.live());
    sessions.launchCheck("s-1", false);
    CHECK(sessions.snapshot()["exit"]["reason"] == "failed_to_start");

    Fixture attachedFixture;
    auto    attached = attachedFixture.make();
    attached.launched(launchResult());
    attached.attach("s-1", 1, attachedFixture.opener());
    attached.launchCheck("s-1", false); // 已经登记：看门狗不管
    CHECK(attached.snapshot()["phase"] == "loading");
}

void replacingAndReuse() {
    Fixture fixture;
    auto    sessions = fixture.make();
    CHECK(sessions.replaceLive("replaced", "x").empty());
    CHECK(!sessions.reusable(""));
    sessions.launched(launchResult("s-1", "w1"));
    sessions.attach("s-1", 1, fixture.opener());
    sessions.runtimeWorld(true, "w1");

    const auto reuse = sessions.reusable("");
    CHECK(reuse && (*reuse)["reused"] == true && (*reuse)["session"] == "s-1" && (*reuse)["world_id"] == "w1"
          && (*reuse)["world_name"] == "World w1" && (*reuse)["phase"] == "in_world" && (*reuse)["world_epoch"] == 1);
    CHECK(sessions.reusable("w1"));
    CHECK(!sessions.reusable("w2"));

    CHECK(sessions.replaceLive("replaced", "被新的启动替换") == "s-1");
    CHECK(sessions.snapshot()["exit"]["reason"] == "replaced" && sessions.snapshot()["exit"]["message"] == "被新的启动替换");
    CHECK(!sessions.reusable(""));
    sessions.launched(launchResult("s-2", "w2"));
    CHECK(sessions.sessionId() == "s-2");
    CHECK((stages(sessions.snapshot()) == std::vector<std::string>{"launch_requested"})); // 新会话有自己的时间线
}

void adoptingUnknownSessions() {
    Fixture fixture;
    auto    sessions = fixture.make();
    // agent 记录丢失：按游戏报告的会话接管，生成新令牌
    auto attached = sessions.attach("s-9", 3, fixture.opener());
    CHECK(attached["token"] == "token-1" && attached["replaced"] == "");
    auto snapshot = sessions.snapshot();
    CHECK(snapshot["session"] == "s-9" && snapshot["phase"] == "loading" && snapshot["attaches"] == 1);
    CHECK((stages(snapshot) == std::vector<std::string>{"adopted", "game_attached"}));

    // 另一个游戏进程登记了新的会话：旧的按 replaced 结束
    attached = sessions.attach("s-10", 4, fixture.opener());
    CHECK(attached["replaced"] == "s-9" && attached["token"] == "token-2");
    CHECK(sessions.sessionId() == "s-10");

    // 同一会话再次登记：game_reattached，令牌不变
    attached = sessions.attach("s-10", 5, fixture.opener());
    CHECK(attached["token"] == "token-2" && attached["replaced"] == "");
    CHECK(sessions.snapshot()["attaches"] == 2 && sessions.snapshot()["pid"] == 5);
    CHECK(stages(sessions.snapshot()).back() == "game_reattached");

    // 已结束的会话被同 ID 的游戏重新登记：视为新的接管
    sessions.gameDied("s-10");
    attached = sessions.attach("s-10", 6, fixture.opener());
    CHECK(sessions.snapshot()["phase"] == "loading" && sessions.snapshot()["attaches"] == 1);
    CHECK(attached["token"] == "token-3");

    sessions.attachFailed("s-10");
    CHECK(sessions.snapshot()["exit"]["reason"] == "died" && sessions.snapshot()["exit"]["message"] == "游戏进程在登记时退出");
}

void agentRestart() {
    Fixture fixture;
    {
        auto sessions = fixture.make();
        sessions.launched(launchResult());
        sessions.attach("s-1", 7, fixture.opener());
        sessions.gameEvent("s-1", "runtime_installed", nullptr);
        sessions.runtimeWorld(true, "w1");
    }
    // agent 重启，游戏还在：等待重新登记，恢复原来的阶段与 world_epoch
    auto restarted = fixture.make();
    CHECK(restarted.restore(true));
    auto snapshot = restarted.snapshot();
    CHECK(snapshot["phase"] == "reattaching" && snapshot["world_epoch"] == 1);
    CHECK(stages(snapshot).back() == "agent_restarted");
    restarted.runtimeWorld(false, ""); // 重新登记之前的世界通知忽略
    CHECK(restarted.snapshot()["phase"] == "reattaching");
    const auto attached = restarted.attach("s-1", 7, fixture.opener());
    CHECK(attached["token"] == "token-1"); // 令牌不持久化：重启后重新生成
    snapshot = restarted.snapshot();
    CHECK(snapshot["phase"] == "in_world" && snapshot["world_epoch"] == 1 && snapshot["attaches"] == 2);
    CHECK(stages(snapshot).back() == "game_reattached");
    restarted.reattachTimeout("s-1"); // 已经重新登记：宽限期到了也不管
    CHECK(restarted.live());

    // 运行时安装标记不持久化：重启后 offline_world_entered 不会再出现，不影响
    restarted.runtimeWorld(false, "");
    restarted.runtimeWorld(true, "w1");
    CHECK(restarted.snapshot()["world_epoch"] == 2);
}

void agentRestartEdgeCases() {
    {
        Fixture fixture;
        {
            auto sessions = fixture.make();
            sessions.launched(launchResult());
        }
        auto restarted = fixture.make();
        CHECK(restarted.restore(true)); // launching 时重启：重新登记后进入 loading
        restarted.attach("s-1", 1, fixture.opener());
        CHECK(restarted.snapshot()["phase"] == "loading");
    }
    {
        Fixture fixture;
        {
            auto sessions = fixture.make();
            sessions.launched(launchResult());
        }
        auto restarted = fixture.make();
        CHECK(!restarted.restore(false)); // 游戏进程已经不在
        const auto snapshot = restarted.snapshot();
        CHECK(snapshot["phase"] == "exited" && snapshot["exit"]["reason"] == "lost"
              && snapshot["exit"]["message"] == "后台服务重启时游戏已经结束");
        CHECK((stages(snapshot) == std::vector<std::string>{"launch_requested", "agent_restarted", "exited"}));
    }
    {
        Fixture fixture;
        {
            auto sessions = fixture.make();
            sessions.launched(launchResult());
            sessions.attach("s-1", 1, fixture.opener());
        }
        auto restarted = fixture.make();
        CHECK(restarted.restore(true));
        restarted.reattachTimeout("other");
        CHECK(restarted.snapshot()["phase"] == "reattaching");
        restarted.reattachTimeout("s-1"); // 宽限期内没有重新登记
        CHECK(restarted.snapshot()["exit"]["message"] == "agent 重启后游戏没有重新连接");
    }
    {
        Fixture fixture;
        {
            auto sessions = fixture.make();
            sessions.launched(launchResult());
            sessions.stop(false);
        }
        auto restarted = fixture.make();
        CHECK(!restarted.restore(true)); // 已结束的会话：只恢复记录，供查看
        CHECK(restarted.snapshot()["exit"]["reason"] == "stopped");
        CHECK(!restarted.live());
    }
    {
        Fixture fixture;
        auto    sessions = fixture.make();
        CHECK(!sessions.restore(true)); // 没有保存的会话
        CHECK(sessions.snapshot()["phase"] == "none");
    }
}

void readsJavaWrittenSessions() {
    // 原 Java 实现写出的格式（org.json 省略空值）：升级后 agent 第一次启动要能接着用
    Fixture fixture;
    fs::create_directories(fixture.file().parent_path());
    std::ofstream(fixture.file(), std::ios::binary)
        << R"({"session":"s-20261216-075334","dir":"/storage/emulated/0/Android/data/dev.netherlink/files/sessions/s-20261216-075334",)"
           R"("world_id":"netherlink_test","world_name":"NetherLink Test","phase":"in_world","pid":8526,"started_at":1797425614000,)"
           R"("attached_at":1797425615000,"world_epoch":3,"attaches":1,"stage":"offline_world_entered",)"
           R"("events":[{"t":1797425614000,"stage":"launch_requested"},{"t":1797425615000,"stage":"game_attached"}]})";
    auto sessions = fixture.make();
    CHECK(sessions.restore(true));
    const auto snapshot = sessions.snapshot();
    CHECK(snapshot["session"] == "s-20261216-075334" && snapshot["world_id"] == "netherlink_test" && snapshot["pid"] == 8526);
    CHECK(snapshot["world_epoch"] == 3 && snapshot["started_at"] == 1797425614000LL);
    CHECK((stages(snapshot) == std::vector<std::string>{"launch_requested", "game_attached", "agent_restarted"}));
    sessions.attach("s-20261216-075334", 8526, fixture.opener());
    CHECK(sessions.snapshot()["phase"] == "in_world");
}

void timelineIsCapped() {
    Fixture fixture;
    auto    sessions = fixture.make();
    sessions.launched(launchResult());
    for (int index = 0; index < 100; ++index) {
        sessions.gameEvent("s-1", "stage_" + std::to_string(index), nullptr);
    }
    const auto list = stages(sessions.snapshot());
    CHECK(list.size() == GameSessions::kMaxEvents);
    CHECK(list.back() == "stage_99" && list.front() == "stage_40");
    CHECK(!sessions.snapshot(false).contains("events"));
}

} // namespace

int main() {
    normalLifecycle();
    withoutRuntime();
    perFrameStagesAreNotRecorded();
    stopping();
    dying();
    launchWatchdog();
    replacingAndReuse();
    adoptingUnknownSessions();
    agentRestart();
    agentRestartEdgeCases();
    readsJavaWrittenSessions();
    timelineIsCapped();
    return nl::test::finish("game_session_tests");
}
