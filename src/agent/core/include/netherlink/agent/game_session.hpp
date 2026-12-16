#pragma once

#include "netherlink/common/error.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace nl::agent {

// 游戏会话的状态机与时间线（原 Java AgentController 的逻辑，行为保持一致）。
//
// 阶段：none → launching（已发出启动）→ loading（游戏进程已登记）→ in_world（玩家加载完成）→ exited；
// agent 重启时游戏还在：reattaching，游戏重新登记后恢复原来的阶段。
// 平台相关的判断（游戏进程是否还在、binder 死亡、系统退出原因）由调用方（Java）查好后作为参数传入，
// 定时检查（启动看门狗、重新登记宽限、停止兜底）也由调用方按时调用对应方法；这里只做状态转换。
//
// 会话连同时间线保存在 stateFile（JSON，字段与原 Java 实现相同，新旧版本可以互读）。
// 线程：不加锁，由调用方保证在同一线程（agent 的 io 线程）上调用。
class GameSessions {
public:
    static constexpr const char* kNone        = "none";
    static constexpr const char* kLaunching   = "launching";
    static constexpr const char* kReattaching = "reattaching";
    static constexpr const char* kLoading     = "loading";
    static constexpr const char* kInWorld     = "in_world";
    static constexpr const char* kExited      = "exited";
    static constexpr std::size_t kMaxEvents   = 60;

    using Clock = std::function<std::int64_t()>; // 毫秒时间戳

    explicit GameSessions(std::filesystem::path stateFile, Clock now = {});

    // 状态变化（含时间线新增事件）后回调；已经保存到 stateFile。
    void setOnChanged(std::function<void()> handler) { onChanged_ = std::move(handler); }

    // 恢复保存的会话。live 会话：游戏进程还在 → reattaching（返回 true，调用方在宽限期后调用 reattachTimeout），
    // 不在 → 判定结束（lost）。
    bool restore(bool gameProcessAlive);
    void reattachTimeout(const std::string& sessionId);

    // ---- 启动 ----
    // launch --reuse：已有活动会话且世界相同（world 为空时任意世界）时返回它的摘要，否则 nullopt。
    [[nodiscard]] std::optional<nlohmann::json> reusable(const std::string& world) const;
    // 发出新的启动之前：结束仍在活动的旧会话（replaced），返回它的 ID（调用方解除它的 binder），没有时为空。
    std::string replaceLive(const std::string& reason, const std::string& message);
    // 启动已经发出（GameLauncher 的结果：session、session_dir、world_id、world_name、runtime_token）。
    void launched(const nlohmann::json& launch);
    // 启动看门狗：会话仍在 launching 时，游戏进程不在 → 结束（failed_to_start），在 → 记 launch_slow。
    void launchCheck(const std::string& sessionId, bool gameProcessAlive);

    // ---- 停止 ----
    // {stopped:false} 或 {stopped:true, session}。没有已登记的游戏进程（hasClient=false）时立即结束；
    // 否则等 binder 死亡（gameDied）或调用方的兜底（stopFallback）。
    nlohmann::json stop(bool hasClient);
    void stopFallback(const std::string& sessionId);

    // ---- 游戏进程 ----
    // :game 登记。会话未知或已结束时按游戏报告的会话接管（adopted），仍在活动的旧会话按 replaced 结束。
    // openToken 在会话还没有运行时令牌时调用（agent 重启后旧令牌已失效）。返回 {token, replaced}：
    // replaced 是被替换的旧会话 ID（调用方解除它的 binder）。
    nlohmann::json attach(const std::string& sessionId, int pid, const std::function<std::string()>& openToken);
    // 登记过程中游戏已经退出（linkToDeath 失败）。
    void attachFailed(const std::string& sessionId);
    // 游戏内运行时报告进出世界（reattaching 时忽略：重新登记会恢复原来的阶段）。
    void runtimeWorld(bool inWorld, const std::string& levelId);
    // 宿主上报的启动证据与阶段（py_* / screen 不进时间线）。
    void gameEvent(const std::string& sessionId, const std::string& stage, const nlohmann::json& detail);
    // 游戏进程的 binder 死亡：停止请求过 → stopped，否则 died。
    void gameDied(const std::string& sessionId);
    // 系统记录的退出原因（ApplicationExitInfo），补到 exit 里。
    void exitDetails(const std::string& sessionId, const nlohmann::json& info);

    // ---- 查询 ----
    [[nodiscard]] bool        live() const;
    [[nodiscard]] std::string sessionId() const { return session_ ? session_->id : std::string(); }
    [[nodiscard]] int         pid() const { return session_ ? session_->pid : 0; }
    // {session, dir, world_id, world_name, phase, pid, started_at, attached_at, world_epoch, attaches, stage, exit, events?}
    // 没有会话时 {phase:"none"}。
    [[nodiscard]] nlohmann::json snapshot(bool withEvents = true) const;

private:
    struct Session {
        std::string     id;
        std::string     dir;
        std::string     worldId;
        std::string     worldName;
        std::string     phase = kNone;
        int             pid   = 0;
        std::int64_t    startedAt  = 0;
        std::int64_t    attachedAt = 0;
        int             worldEpoch = 0;
        int             attaches   = 0;
        std::string     token;
        std::string     lastStage;
        std::string     resumePhase;
        bool            stopRequested    = false;
        bool            runtimeInstalled = false;
        nlohmann::json  exit = nullptr;
        std::deque<nlohmann::json> events;

        [[nodiscard]] bool live() const { return phase != kNone && phase != kExited; }
    };

    void addEvent(Session& target, const std::string& stage, const nlohmann::json& detail);
    void finishExit(Session& target, const std::string& reason, const std::string& message, const nlohmann::json& detail);
    [[nodiscard]] bool current(const std::string& sessionId) const { return session_ && session_->id == sessionId; }
    void changed(bool persist = true);
    [[nodiscard]] static nlohmann::json toJson(const Session& session, bool withEvents);

    std::filesystem::path  stateFile_;
    Clock                  now_;
    std::optional<Session> session_;
    std::function<void()>  onChanged_;
};

} // namespace nl::agent
