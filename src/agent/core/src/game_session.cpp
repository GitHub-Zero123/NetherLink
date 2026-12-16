#include "netherlink/agent/game_session.hpp"

#include <chrono>
#include <fstream>
#include <system_error>

namespace nl::agent {

namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;

std::int64_t systemNow() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string text(const json& value, const char* key) {
    const auto found = value.find(key);
    return found != value.end() && found->is_string() ? found->get<std::string>() : std::string();
}

template <class T>
T number(const json& value, const char* key) {
    const auto found = value.find(key);
    return found != value.end() && found->is_number() ? found->get<T>() : T{};
}

} // namespace

GameSessions::GameSessions(fs::path stateFile, Clock now) : stateFile_(std::move(stateFile)), now_(now ? std::move(now) : Clock(systemNow)) {}

// ---- 持久化与通知 -------------------------------------------------------------

json GameSessions::toJson(const Session& session, const bool withEvents) {
    // 与原 Java（org.json）的输出一致：值为空的字段省略
    json value{{"session", session.id},           {"phase", session.phase},          {"pid", session.pid},
               {"started_at", session.startedAt}, {"attached_at", session.attachedAt}, {"world_epoch", session.worldEpoch},
               {"attaches", session.attaches}};
    for (const auto& [key, field] : {std::pair{"dir", &session.dir}, std::pair{"world_id", &session.worldId},
                                     std::pair{"world_name", &session.worldName}, std::pair{"stage", &session.lastStage}}) {
        if (!field->empty()) {
            value[key] = *field;
        }
    }
    if (!session.exit.is_null()) {
        value["exit"] = session.exit;
    }
    if (withEvents) {
        json events = json::array();
        for (const auto& event : session.events) {
            events.push_back(event);
        }
        value["events"] = std::move(events);
    }
    return value;
}

void GameSessions::changed(const bool persist) {
    if (session_ && persist) {
        std::error_code error;
        fs::create_directories(stateFile_.parent_path(), error);
        auto temp = stateFile_;
        temp += ".tmp";
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << toJson(*session_, true).dump(); // 时间线随会话保存，agent 重启后仍可查看
        }
        fs::rename(temp, stateFile_, error);
    }
    if (onChanged_) {
        onChanged_();
    }
}

void GameSessions::addEvent(Session& target, const std::string& stage, const json& detail) {
    json event{{"t", now_()}, {"stage", stage}};
    if (!detail.is_null()) {
        event["detail"] = detail;
    }
    target.events.push_back(std::move(event));
    while (target.events.size() > kMaxEvents) {
        target.events.pop_front();
    }
}

void GameSessions::finishExit(Session& target, const std::string& reason, const std::string& message, const json& detail) {
    target.phase = kExited;
    target.exit  = json{{"reason", reason}, {"message", message}, {"at", now_()}};
    if (!detail.is_null()) {
        target.exit["detail"] = detail;
    }
    addEvent(target, "exited", target.exit);
}

// ---- 恢复 ------------------------------------------------------------------

bool GameSessions::restore(const bool gameProcessAlive) {
    std::ifstream in(stateFile_, std::ios::binary);
    if (!in) {
        return false;
    }
    const auto saved = json::parse(in, nullptr, false);
    if (!saved.is_object() || text(saved, "session").empty()) {
        return false;
    }
    Session restored;
    restored.id         = text(saved, "session");
    restored.dir        = text(saved, "dir");
    restored.worldId    = text(saved, "world_id");
    restored.worldName  = text(saved, "world_name");
    restored.phase      = text(saved, "phase").empty() ? std::string(kNone) : text(saved, "phase");
    restored.pid        = number<int>(saved, "pid");
    restored.startedAt  = number<std::int64_t>(saved, "started_at");
    restored.attachedAt = number<std::int64_t>(saved, "attached_at");
    restored.worldEpoch = number<int>(saved, "world_epoch");
    restored.attaches   = number<int>(saved, "attaches");
    restored.lastStage  = text(saved, "stage");
    if (const auto exit = saved.find("exit"); exit != saved.end() && exit->is_object()) {
        restored.exit = *exit;
    }
    if (const auto events = saved.find("events"); events != saved.end() && events->is_array()) {
        for (const auto& event : *events) {
            if (event.is_object()) {
                restored.events.push_back(event);
            }
        }
    }
    session_ = std::move(restored);
    if (!session_->live()) {
        return false;
    }
    // 游戏进程已经不在（例如应用被更新、整个应用被结束）：直接判定会话结束，不必等待
    if (!gameProcessAlive) {
        addEvent(*session_, "agent_restarted", nullptr);
        finishExit(*session_, "lost", "后台服务重启时游戏已经结束", nullptr);
        changed();
        return false;
    }
    // agent 重启时游戏还在：它的绑定会让它很快重新登记；等不到就判定游戏已随 agent 一起结束
    session_->resumePhase = session_->phase == kLaunching ? std::string(kLoading) : session_->phase;
    session_->phase       = kReattaching;
    addEvent(*session_, "agent_restarted", nullptr);
    changed();
    return true;
}

void GameSessions::reattachTimeout(const std::string& sessionId) {
    if (current(sessionId) && session_->phase == kReattaching) {
        finishExit(*session_, "lost", "agent 重启后游戏没有重新连接", nullptr);
        changed();
    }
}

// ---- 启动与停止 --------------------------------------------------------------

std::optional<json> GameSessions::reusable(const std::string& world) const {
    if (!live() || (!world.empty() && world != session_->worldId)) {
        return std::nullopt;
    }
    json value{{"reused", true}, {"session", session_->id}, {"phase", session_->phase}, {"world_epoch", session_->worldEpoch}};
    if (!session_->worldId.empty()) {
        value["world_id"] = session_->worldId;
    }
    if (!session_->worldName.empty()) {
        value["world_name"] = session_->worldName;
    }
    return value;
}

std::string GameSessions::replaceLive(const std::string& reason, const std::string& message) {
    if (!live()) {
        return {};
    }
    finishExit(*session_, reason, message, nullptr);
    changed();
    return session_->id;
}

void GameSessions::launched(const json& launch) {
    Session next;
    next.id        = text(launch, "session");
    next.dir       = text(launch, "session_dir");
    next.worldId   = text(launch, "world_id");
    next.worldName = text(launch, "world_name");
    next.token     = text(launch, "runtime_token");
    next.phase     = kLaunching;
    next.startedAt = now_();
    addEvent(next, "launch_requested", nullptr);
    session_ = std::move(next);
    changed();
}

void GameSessions::launchCheck(const std::string& sessionId, const bool gameProcessAlive) {
    if (!current(sessionId) || session_->phase != kLaunching) {
        return;
    }
    if (!gameProcessAlive) {
        finishExit(*session_, "failed_to_start", "游戏进程没有启动或已退出，且未连接 agent", nullptr);
    } else {
        addEvent(*session_, "launch_slow", nullptr);
    }
    changed();
}

json GameSessions::stop(const bool hasClient) {
    if (!live()) {
        return json{{"stopped", false}};
    }
    session_->stopRequested = true;
    addEvent(*session_, "stop_requested", nullptr);
    if (!hasClient) {
        finishExit(*session_, "stopped", "已停止", nullptr);
    }
    changed();
    return json{{"stopped", true}, {"session", session_->id}};
}

void GameSessions::stopFallback(const std::string& sessionId) {
    if (current(sessionId) && session_->live()) {
        finishExit(*session_, "stopped", "已停止", nullptr);
        changed();
    }
}

// ---- 游戏进程 --------------------------------------------------------------

json GameSessions::attach(const std::string& sessionId, const int pid, const std::function<std::string()>& openToken) {
    std::string replaced;
    if (!session_ || session_->id != sessionId || session_->phase == kExited) {
        if (live()) {
            replaced = session_->id;
            finishExit(*session_, "replaced", "另一个游戏进程登记了新的会话", nullptr);
        }
        Session adopted;
        adopted.id        = sessionId;
        adopted.startedAt = now_();
        addEvent(adopted, "adopted", nullptr);
        session_ = std::move(adopted);
    }
    auto& target = *session_;
    if (target.token.empty() && openToken) {
        target.token = openToken(); // agent 重启后：新的接入点，旧令牌已失效
    }
    target.pid        = pid;
    target.attachedAt = now_();
    ++target.attaches;
    if (target.phase == kReattaching && !target.resumePhase.empty()) {
        target.phase = target.resumePhase;
        target.resumePhase.clear();
    } else if (target.phase == kLaunching || target.phase == kReattaching || target.phase == kNone) {
        target.phase = kLoading;
    }
    addEvent(target, target.attaches == 1 ? "game_attached" : "game_reattached", nullptr);
    changed();
    return json{{"token", target.token}, {"replaced", replaced}};
}

void GameSessions::attachFailed(const std::string& sessionId) {
    if (current(sessionId)) {
        finishExit(*session_, "died", "游戏进程在登记时退出", nullptr);
        changed();
    }
}

void GameSessions::runtimeWorld(const bool inWorld, const std::string& levelId) {
    if (!live() || session_->phase == kReattaching) {
        return;
    }
    const json detail{{"level_id", levelId}};
    if (inWorld && session_->phase != kInWorld) {
        session_->phase = kInWorld;
        ++session_->worldEpoch;
        addEvent(*session_, "world_entered", detail);
    } else if (!inWorld && session_->phase == kInWorld) {
        session_->phase = kLoading;
        addEvent(*session_, "world_left", detail);
    } else {
        return;
    }
    changed();
}

void GameSessions::gameEvent(const std::string& sessionId, const std::string& stage, const json& detail) {
    if (!current(sessionId) || stage.empty()) {
        return;
    }
    // 每帧级别的请求记录不进入时间线，也不写盘（只更新 stage）
    const bool record = !stage.starts_with("py_") && stage != "screen";
    if (record) {
        addEvent(*session_, stage, detail);
    }
    session_->lastStage = stage;
    if (stage == "runtime_installed") {
        session_->runtimeInstalled = true;
    }
    // 有游戏内运行时时，阶段只以它的 runtime.world 为准：它等玩家加载完成才报告进入世界，
    // 而宿主的 offline_world_entered 在 level_id 有效时就到了（比加载完成早 10–15 秒），只留作时间线证据。
    // 没有运行时（例如安装失败）时仍用它推进阶段；runtime.world 先到时同一次进入只计一次。
    bool entered = false;
    if (stage == "offline_world_entered" && !session_->runtimeInstalled && session_->phase != kInWorld) {
        session_->phase = kInWorld;
        ++session_->worldEpoch;
        entered = true;
    }
    changed(record || entered);
}

void GameSessions::gameDied(const std::string& sessionId) {
    if (!current(sessionId) || !session_->live()) {
        return;
    }
    if (session_->stopRequested) {
        finishExit(*session_, "stopped", "已停止", nullptr);
    } else {
        finishExit(*session_, "died", "游戏进程退出", nullptr);
    }
    changed();
}

void GameSessions::exitDetails(const std::string& sessionId, const json& info) {
    if (!current(sessionId) || !session_->exit.is_object() || !info.is_object()) {
        return;
    }
    for (const auto* key : {"system_reason", "system_description", "status", "importance"}) {
        if (info.contains(key)) {
            session_->exit[key] = info[key];
        }
    }
    changed();
}

// ---- 查询 ------------------------------------------------------------------

bool GameSessions::live() const {
    return session_ && session_->live();
}

json GameSessions::snapshot(const bool withEvents) const {
    return session_ ? toJson(*session_, withEvents) : json{{"phase", kNone}};
}

} // namespace nl::agent
