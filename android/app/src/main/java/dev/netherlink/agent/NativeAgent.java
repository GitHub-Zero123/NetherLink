package dev.netherlink.agent;

/**
 * libnetherlink_agent.so 的 Java 入口。只在 :agent 进程（以及显示版本信息的主进程）加载，游戏进程不加载。
 * 除 version/abi 外，所有方法都会把工作投递到原生 io 线程；request 会阻塞到有结果为止，不要在主线程调用。
 */
public final class NativeAgent {
    static {
        System.loadLibrary("netherlink_agent");
    }

    private NativeAgent() {}

    public static native String version();

    /** 本进程实际运行的 ABI（模拟器上用于确认宿主是否以 arm64 启动）。 */
    public static native String abi();

    /**
     * App 私有目录：internal = getFilesDir（Mod 与存档配置），external = getExternalFilesDir（引擎放存档的地方，可为 null）。
     * 须在 start 之前调用。
     */
    public static native void setDataDirs(String internal, String external);

    public static void setDataDirs(android.content.Context context) {
        java.io.File external = context.getExternalFilesDir(null);
        setDataDirs(context.getFilesDir().getAbsolutePath(), external != null ? external.getAbsolutePath() : null);
    }

    /** 幂等：启动 io 线程与运行时接入点，返回本机回环端口；失败返回 0。 */
    public static native int start();

    /** 为下一次启动游戏生成会话令牌；旧连接随之关闭。未启动时返回 null。 */
    public static native String openRuntimeSession();

    /** 运行时接入点状态（JSON）。 */
    public static native String status();

    /** 把请求原样转发给游戏内运行时，返回 {"ok":true,"result":...} 或 {"ok":false,"error":{...}}。 */
    public static native String request(String method, String paramsJson, int timeoutMs);

    /**
     * 连接（或改连）PC：设备主动拨号 endpoint（nl+tcp://host:port），以 token 完成握手，断线后自动重连。
     * 返回 {"ok":true,"link":{...}} 或 {"ok":false,"error":{...}}。
     */
    public static native String connectPc(String endpoint, String token, String deviceId, String deviceName, boolean pairing, boolean automatic, boolean discover);
    public static native int testRoute(String endpoint);

    public static native void retryPcIfWaiting();

    /** 取走配对成功后的地址和长期令牌（只返回一次）；没有新令牌时返回 null。 */
    public static native String takeIssuedPairing();

    /** 断开 PC 链路并停止重连。 */
    public static native void disconnectPc();

    // ---- Safaia：用户调试路线的日志与执行（design.md §16）。与游戏的连接在原生线程上建立 ----

    /** 幂等；失败（例如无法监听）返回 false。 */
    public static native boolean safaiaStart();

    public static native void safaiaStop();

    /** {"running", "listen", "sessions":[{id, client, remote, ready}], "last_seq", "errors", "last_error"} */
    public static native String safaiaStatus();

    /** 序号大于 after 的日志行：{"next", "dropped", "lines":[{seq, t, level, session, text}]}。 */
    public static native String safaiaLogs(long after, int limit);

    public static native void safaiaClear();

    /** 在 "client" 或 "server" 执行代码，返回发出的会话数（0 表示没有连接上的游戏）。 */
    public static native int safaiaRun(String side, String code);

    // ---- PC 发起、交给 Java 处理的请求（见 AgentBridge），以及推给 PC 的应用状态 ----

    /** 回复 AgentBridge.onPcRequest 收到的请求：{"ok":true,...} 或 {"ok":false,"error":{code,message}}。 */
    public static native void completeRequest(long id, String resultJson);

    /** 应用状态（游戏会话、dev 运行时、就绪条件）变化：供 agent.status 读取，并作为 agent.state 通知推给 PC。 */
    public static native void publishState(String stateJson);

    /**
     * 游戏会话状态机（原生 GameSessions）的一个操作：op 与参数见 agent_jni.cpp 的 sessionOnIo，返回 JSON 文本。
     * 在调用线程上阻塞到原生 io 线程处理完；不能在原生回调（AgentBridge）里同步调用。
     */
    public static native String session(String op, String argsJson);
}
