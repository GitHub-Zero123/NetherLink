// :agent 进程对本应用其他进程（主界面、:game）提供的接口。不导出，外部应用无法绑定。
// 所有返回值与参数中的 JSON 都是 UTF-8 文本；失败以 {"ok":false,"error":{code,message}} 表示，不抛异常。
package dev.netherlink.agent;

import dev.netherlink.agent.IAgentListener;
import dev.netherlink.agent.IGameClient;

interface IAgentService {
    // 整体状态快照：agent、dev 运行时、PC 链路、游戏会话
    String getState();
    void registerListener(IAgentListener listener);
    void unregisterListener(IAgentListener listener);

    // 游戏生命周期（与 PC 的 game.launch / game.stop 走同一实现）
    String launchGame(String requestJson);
    String stopGame();

    // 首次确认 dev 运行时
    String confirmRuntime();

    // PC 链路。connectPc：用已知的长期令牌连接并立即保存；
    // pairPc：用配对码或二维码里的一次性令牌连接，电脑签发长期令牌后才保存（design.md §6.2）
    String connectPc(String endpoint, String token);
    String pairPc(String endpoint, String code);
    String savePresets(String data);
    String testRoute(String uri);
    void disconnectPc();

    // 用户调试路线（design.md §16）：开关悬浮控制台；开启时 agent 经 Safaia 连接手机上运行的游戏
    String setConsole(boolean enabled);

    // :game 进程启动或 agent 重启后调用：登记游戏会话，返回运行时接入点 {"port":..,"token":..}
    String attachGame(String sessionId, int pid, IGameClient client);
    oneway void reportGameEvent(String sessionId, String stage, String detailJson);
}
