package dev.netherlink.agent;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.PowerManager;
import android.os.Process;
import android.os.RemoteCallbackList;
import android.os.RemoteException;
import android.os.SystemClock;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.SecureRandom;
import java.util.ArrayDeque;
import java.util.List;

import dev.netherlink.runtime.DevRuntime;

/**
 * :agent 进程的控制中心：Android 平台相关的部分（拉起与结束游戏进程、binder 死亡通知、系统退出原因、
 * 保活锁、状态推送、PC 链路设置）。游戏会话的状态机与时间线在原生 agent（GameSessions，见 game_session.hpp），
 * 这里查好平台信息后经 NativeAgent.session 交给它；定时检查（启动看门狗、重新登记宽限、停止兜底）也从这里按时触发。
 * 主界面、:game 进程（经 IAgentService）与调试意图（经 AgentService）都走这里，PC 侧的 game.* 之后也接到这里。
 *
 * 不变量：游戏不会在没有 agent 的情况下运行。
 * - :game 以 BIND_IMPORTANT 绑定 agent：游戏在前台时 agent 与它同等重要，基本不会被回收；
 * - agent 崩溃后系统会因绑定而自动重启它；游戏重新登记（attachGame）后拿到新的运行时接入点，会话继续；
 * - agent 一段时间内没有回来，游戏自行退出（见 dev.netherlink.game.AgentLink）；
 * - 游戏进程退出时，agent 通过 IGameClient 的 binder 死亡通知立即得知，并读取系统记录的退出原因。
 *
 * 线程：binder 调用来自 binder 线程，内部状态用本对象加锁；推送与定时任务在 control 线程上执行。
 */
final class AgentController {
    private static final String TAG = "NetherLink";
    private static final String LINK_SETTINGS = "pc-link.json";
    private static final String DEVICE_ID = "device-id.txt";

    private static final long LAUNCH_WATCHDOG_MS = 60_000;
    private static final long REATTACH_GRACE_MS = 20_000;
    private static final long STOP_FALLBACK_MS = 3_000;
    private static final long PUSH_INTERVAL_MS = 1_000;
    private static final long RUNTIME_CACHE_MS = 5_000;

    // 阶段名（与原生 GameSessions 相同），通知栏文案用
    static final String PHASE_NONE = "none";
    static final String PHASE_LAUNCHING = "launching";   // 已发出启动，游戏进程尚未登记
    static final String PHASE_REATTACHING = "reattaching"; // agent 重启后等待游戏重新登记
    static final String PHASE_LOADING = "loading";       // 游戏进程已登记，尚未进入世界
    static final String PHASE_IN_WORLD = "in_world";
    static final String PHASE_EXITED = "exited";

    interface ChangeListener {
        void onStateChanged(JSONObject state);

        /** 悬浮控制台开关变化（在 control 线程上调用）。 */
        default void onConsoleChanged(boolean enabled) {}
    }

    private static AgentController instance;

    /** 已创建的实例；agent 尚未启动时为 null（供原生回调使用，不创建实例）。 */
    static synchronized AgentController peek() {
        return instance;
    }

    static synchronized AgentController get(Context context) {
        if (instance == null) {
            instance = new AgentController(context.getApplicationContext());
        }
        return instance;
    }

    private final Context app;

    Context appContext() {
        return app;
    }
    private final Handler handler;
    private final RemoteCallbackList<IAgentListener> listeners = new RemoteCallbackList<>();
    private final long startedAt = System.currentTimeMillis();
    private final PowerManager.WakeLock gameWakeLock;
    private final WifiManager.WifiLock wifiLock;
    private int runtimePort;
    // 当前会话已登记的游戏进程（binder 是平台对象，留在 Java）；会话本身在原生侧
    private String clientSession;
    private IGameClient gameClient;
    private IBinder.DeathRecipient gameDeath;
    private ChangeListener changeListener;
    private String lastPushed;
    private DevRuntime.Info runtimeCache;
    private String runtimeError;
    private long runtimeCachedAt;
    private String linkEndpoint;
    private ConnectionPresets presets = new ConnectionPresets();

    private AgentController(Context app) {
        this.app = app;
        HandlerThread thread = new HandlerThread("agent-control");
        thread.start();
        handler = new Handler(thread.getLooper());
        PowerManager power = app.getSystemService(PowerManager.class);
        gameWakeLock = power.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "NetherLink:game");
        gameWakeLock.setReferenceCounted(false);
        WifiManager wifi = app.getSystemService(WifiManager.class);
        // Android 10+ 用低延迟模式（design.md §6.3）；更早的系统退回高性能模式
        int mode = Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q
                ? WifiManager.WIFI_MODE_FULL_LOW_LATENCY : legacyHighPerfMode();
        wifiLock = wifi.createWifiLock(mode, "NetherLink:link");
        wifiLock.setReferenceCounted(false);
    }

    @SuppressWarnings("deprecation")
    private static int legacyHighPerfMode() {
        return WifiManager.WIFI_MODE_FULL_HIGH_PERF;
    }

    // ---- 启动 ----------------------------------------------------------------

    /** 由 AgentService.onCreate 调用：启动原生 agent、恢复会话、恢复 PC 链路。返回运行时端口（失败为 0）。 */
    synchronized int start(ChangeListener listener) {
        changeListener = listener;
        if (runtimePort <= 0) {
            NativeAgent.setDataDirs(app);
            runtimePort = NativeAgent.start();
        }
        restoreSession();
        if (AgentPrefs.consoleEnabled(app)) {
            setConsole(true);
        }
        JSONObject saved = readJson(new File(app.getFilesDir(), LINK_SETTINGS));
        if (saved != null && runtimePort > 0) {
            try {
                presets = ConnectionPresets.from(saved);
                connectPc(presets, saved.optString("token"), LinkMode.RESTORE, !saved.has("presets"));
            } catch (JSONException | IllegalArgumentException e) {
                Log.w(TAG, "Invalid saved connection presets");
            }
        }
        scheduleTick();
        changed();
        return runtimePort;
    }

    private void restoreSession() {
        // 游戏进程已经不在（例如应用被更新、整个应用被结束）时原生侧直接判定会话结束；
        // 还在时进入 reattaching：它的绑定会让它很快重新登记，等不到就判定游戏已随 agent 一起结束
        JSONObject restored = session("restore", args("game_alive", GameLauncher.findGamePid(app) > 0));
        if (restored != null && restored.optBoolean("reattach")) {
            final String id = restored.optString("session");
            handler.postDelayed(() -> session("reattach_timeout", args("session", id)), REATTACH_GRACE_MS);
        }
        updateLocks();
    }

    // ---- 游戏生命周期 --------------------------------------------------------

    synchronized JSONObject launch(GameLauncher.Request request) {
        // 新的启动替换旧会话：旧进程由 GameLauncher 结束，旧会话按"被替换"收尾
        JSONObject replaced = session("replace_live", args("reason", "replaced", "message", "被新的启动替换"));
        if (replaced != null && !replaced.optString("replaced").isEmpty()) {
            unlinkClient();
        }
        JSONObject result = GameLauncher.launch(app, request);
        if (!result.optBoolean("ok")) {
            changed();
            return result;
        }
        session("launched", result);
        result.remove("runtime_token"); // 令牌只留在 agent 与游戏之间
        updateLocks();
        final String id = result.optString("session");
        handler.postDelayed(() -> checkLaunch(id), LAUNCH_WATCHDOG_MS);
        changed();
        return result;
    }

    private synchronized void checkLaunch(String id) {
        session("launch_check", args("session", id, "game_alive", GameLauncher.findGamePid(app) > 0));
    }

    synchronized JSONObject stop() {
        try {
            String current = currentSessionId();
            boolean hasClient = gameClient != null && current != null && current.equals(clientSession);
            JSONObject stopped = session("stop", args("has_client", hasClient));
            if (stopped == null || !stopped.optBoolean("stopped")) {
                return new JSONObject().put("ok", true).put("stopped", false);
            }
            final String id = stopped.optString("session");
            GameLauncher.killGameProcess(app);
            if (hasClient) {
                // 等 binder 死亡通知；收不到时兜底结束
                handler.postDelayed(() -> {
                    synchronized (AgentController.this) {
                        if (id.equals(clientSession)) {
                            unlinkClient();
                        }
                        session("stop_fallback", args("session", id));
                    }
                }, STOP_FALLBACK_MS);
            }
            updateLocks();
            changed();
            return new JSONObject().put("ok", true).put("stopped", true).put("session", id);
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    /** :game 登记。返回运行时接入点；会话未知时（例如 agent 重启且记录丢失）原生侧按游戏报告的会话接管。 */
    synchronized JSONObject attachGame(String sessionId, int pid, IGameClient client) {
        try {
            if (runtimePort <= 0) {
                NativeAgent.setDataDirs(app);
                runtimePort = NativeAgent.start();
                if (runtimePort <= 0) {
                    return failure("internal_error", "运行时接入点未能启动");
                }
            }
            JSONObject attached = session("attach", args("session", sessionId, "pid", pid));
            if (attached == null || !attached.has("token")) {
                return failure("internal_error", "agent 无法登记游戏会话");
            }
            unlinkClient(); // 旧的游戏进程（被替换的会话，或同一会话之前的登记）
            final String id = sessionId;
            IBinder.DeathRecipient death = () -> onGameDied(id, pid);
            try {
                client.asBinder().linkToDeath(death, 0);
            } catch (RemoteException e) {
                // 登记过程中游戏已经退出
                session("attach_failed", args("session", sessionId));
                return failure("game_not_running", "游戏进程已退出");
            }
            clientSession = sessionId;
            gameClient = client;
            gameDeath = death;
            updateLocks();
            changed();
            return new JSONObject().put("ok", true).put("port", runtimePort).put("token", attached.optString("token"));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    /** 宿主上报的启动证据与阶段（进出世界由原生侧从游戏内运行时直接得知）。 */
    void onGameEvent(String sessionId, String stage, String detailJson) {
        if (sessionId == null || stage == null) {
            return;
        }
        Object detail = null;
        if (detailJson != null) {
            try {
                detail = new JSONObject(detailJson);
            } catch (JSONException ignored) {
                // 非 JSON 的细节忽略
            }
        }
        session("game_event", args("session", sessionId, "stage", stage, "detail", detail));
    }

    private void onGameDied(String sessionId, int pid) {
        synchronized (this) {
            if (sessionId.equals(clientSession)) {
                gameClient = null;
                gameDeath = null;
                clientSession = null;
            }
            session("game_died", args("session", sessionId));
            updateLocks();
        }
        // 系统的退出记录可能稍后才可读
        handler.postDelayed(() -> enrichExit(sessionId, pid), 800);
    }

    private void enrichExit(String sessionId, int pid) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R || pid <= 0) {
            return;
        }
        ActivityManager manager = app.getSystemService(ActivityManager.class);
        List<ApplicationExitInfo> infos = manager.getHistoricalProcessExitReasons(app.getPackageName(), pid, 1);
        if (infos.isEmpty()) {
            return;
        }
        ApplicationExitInfo info = infos.get(0);
        try {
            JSONObject details = new JSONObject()
                    .put("system_reason", exitReasonName(info.getReason()))
                    .put("system_description", info.getDescription())
                    .put("status", info.getStatus())
                    .put("importance", info.getImportance());
            session("exit_details", args("session", sessionId, "info", details));
        } catch (JSONException ignored) {
            // 不影响会话
        }
    }

    private void unlinkClient() {
        if (gameClient != null && gameDeath != null) {
            try {
                gameClient.asBinder().unlinkToDeath(gameDeath, 0);
            } catch (RuntimeException ignored) {
                // 已经死亡
            }
        }
        gameClient = null;
        gameDeath = null;
        clientSession = null;
    }

    // ---- 原生会话状态机 --------------------------------------------------------

    /** 原生 GameSessions 的一个操作（op 见 agent_jni.cpp 的 sessionOnIo），返回结果；没有结果（null）或 agent 未启动时为 null。 */
    private static JSONObject session(String op, JSONObject arguments) {
        String raw = NativeAgent.session(op, arguments == null ? "{}" : arguments.toString());
        if (raw == null || raw.equals("null")) {
            return null;
        }
        try {
            JSONObject result = new JSONObject(raw);
            if (result.has("error") && !result.optBoolean("ok", true)) {
                Log.w(TAG, "session " + op + " failed: " + raw);
                return null;
            }
            return result;
        } catch (JSONException e) {
            Log.w(TAG, "session " + op + " returned " + raw);
            return null;
        }
    }

    private static JSONObject args(Object... pairs) {
        JSONObject value = new JSONObject();
        try {
            for (int index = 0; index + 1 < pairs.length; index += 2) {
                value.put((String) pairs[index], pairs[index + 1] == null ? JSONObject.NULL : pairs[index + 1]);
            }
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
        return value;
    }

    private static boolean sessionLive() {
        JSONObject live = session("live", null);
        return live != null && live.optBoolean("live");
    }

    private static String currentSessionId() {
        JSONObject live = session("live", null);
        String id = live != null ? live.optString("session", "") : "";
        return id.isEmpty() ? null : id;
    }

    private static String exitReasonName(int reason) {
        switch (reason) {
            case ApplicationExitInfo.REASON_EXIT_SELF: return "exit_self";
            case ApplicationExitInfo.REASON_SIGNALED: return "signaled";
            case ApplicationExitInfo.REASON_LOW_MEMORY: return "low_memory";
            case ApplicationExitInfo.REASON_CRASH: return "crash";
            case ApplicationExitInfo.REASON_CRASH_NATIVE: return "crash_native";
            case ApplicationExitInfo.REASON_ANR: return "anr";
            case ApplicationExitInfo.REASON_INITIALIZATION_FAILURE: return "initialization_failure";
            case ApplicationExitInfo.REASON_PERMISSION_CHANGE: return "permission_change";
            case ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: return "excessive_resource_usage";
            case ApplicationExitInfo.REASON_USER_REQUESTED: return "user_requested";
            case ApplicationExitInfo.REASON_USER_STOPPED: return "user_stopped";
            case ApplicationExitInfo.REASON_DEPENDENCY_DIED: return "dependency_died";
            case ApplicationExitInfo.REASON_OTHER: return "other";
            default: return "unknown";
        }
    }

    // ---- dev 运行时 ----------------------------------------------------------

    synchronized JSONObject confirmRuntime() {
        try {
            DevRuntime.Info info = DevRuntime.detect(app);
            // 未验证的版本也可以确认（向导里已经告知风险）；只有引擎库缺失时无法使用
            if (!info.engineLibraryPresent) {
                return failure("runtime_engine_missing", "dev 版 " + info.versionName + " 缺少引擎库 libminecraftpe.so（需要 arm64 版本）");
            }
            DevRuntime.confirm(app, info);
            runtimeCachedAt = 0;
            changed();
            return new JSONObject().put("ok", true);
        } catch (DevRuntime.NotInstalledException e) {
            return failure("runtime_not_installed", e.getMessage());
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    private JSONObject runtimeJson() throws JSONException {
        long now = SystemClock.uptimeMillis();
        if (runtimeCachedAt == 0 || now - runtimeCachedAt > RUNTIME_CACHE_MS) {
            runtimeCachedAt = now;
            try {
                runtimeCache = DevRuntime.detect(app);
                runtimeError = null;
            } catch (DevRuntime.NotInstalledException e) {
                runtimeCache = null;
                runtimeError = e.getMessage();
            }
        }
        if (runtimeCache == null) {
            return new JSONObject().put("installed", false).put("message", runtimeError);
        }
        DevRuntime.Info info = runtimeCache;
        return new JSONObject()
                .put("installed", true)
                .put("package", info.packageName)
                .put("version", info.versionName)
                .put("version_code", info.versionCode)
                .put("signer", info.signerSha256)
                .put("verified", info.verified)
                .put("verified_versions", new JSONArray(java.util.Arrays.asList(DevRuntime.VERIFIED_SERIES)))
                .put("usable", info.engineLibraryPresent)
                .put("engine_present", info.engineLibraryPresent)
                .put("confirmed", DevRuntime.isConfirmed(app, info));
    }

    // ---- PC 链路设置 ---------------------------------------------------------

    static boolean hasSavedPc(Context context) {
        return new File(context.getFilesDir(), LINK_SETTINGS).isFile();
    }

    // 配对码有总时限；恢复和直接设置长期凭据时不能因为电脑暂时离线而停止重连。
    enum LinkMode { PAIR, RESTORE, SAVE }

    synchronized JSONObject connectPc(String endpoint, String token, LinkMode mode) {
        if (endpoint == null || endpoint.isEmpty()) return failure("invalid_argument", "缺少电脑地址");
        try {
            ConnectionPresets next = ConnectionPresets.from(new JSONObject().put("endpoint", withUsbFirst(endpoint)));
            return connectPc(next, token, mode, true);
        } catch (JSONException e) {
            return failure("invalid_argument", "地址无效");
        }
    }

    synchronized JSONObject savePresets(String data) {
        collectIssuedPairing();
        JSONObject saved = readJson(new File(app.getFilesDir(), LINK_SETTINGS));
        if (saved == null) return failure("invalid_argument", "请先配对电脑");
        try {
            ConnectionPresets next = ConnectionPresets.from(new JSONObject(data));
            next.validate();
            String key = saved.optString("token");
            if (key.length() != 32) return failure("invalid_argument", "请先使用新版电脑端配对");
            return connectPc(next, key, LinkMode.SAVE, false);
        } catch (JSONException | IllegalArgumentException e) {
            return failure("invalid_argument", e.getMessage());
        }
    }

    private JSONObject connectPc(ConnectionPresets next, String token, LinkMode mode, boolean discover) {
        String endpoint = next.targets();
        if (endpoint.isEmpty() || token == null || token.isEmpty()) return failure("invalid_argument", "缺少地址或凭据");
        collectIssuedPairing();
        try {
            boolean unchanged = mode == LinkMode.SAVE && !discover && endpoint.equals(linkEndpoint)
                    && next.selection.equals(presets.selection);
            String deviceName = Build.MANUFACTURER + " " + Build.MODEL;
            JSONObject result = unchanged ? new JSONObject().put("ok", true) :
                    new JSONObject(NativeAgent.connectPc(endpoint, token, deviceId(), deviceName,
                            mode == LinkMode.PAIR, ConnectionPresets.AUTO.equals(next.selection), discover));
            if (result.optBoolean("ok") && mode == LinkMode.SAVE) {
                JSONObject saved = discover ? new JSONObject().put("endpoint", endpoint) : next.json();
                if (!write(new File(app.getFilesDir(), LINK_SETTINGS), saved.put("token", token).toString()))
                    return failure("internal_error", "无法保存连接预设");
            }
            if (result.optBoolean("ok")) {
                linkEndpoint = endpoint;
                if (mode != LinkMode.PAIR) presets = next;
            }
            updateLocks();
            changed();
            return result;
        } catch (JSONException e) {
            return failure("internal_error", "agent 返回了无法解析的结果");
        }
    }

    /**
     * 端点列表（逗号分隔）最前面加上本机回环端点：电脑开了 USB 路线（nlk usb on）时，adb reverse 把它转到电脑，
     * 线插着就走 USB，拔掉后原生链路自动换到后面的局域网端点。端口与列表里第一个 nl+tcp 端点相同。
     */
    static String withUsbFirst(String endpoints) {
        java.util.List<String> list = new java.util.ArrayList<>();
        for (String item : endpoints.split(",")) {
            item = item.trim();
            if (!item.isEmpty() && !list.contains(item)) {
                list.add(item);
            }
        }
        String port = null;
        for (String item : list) {
            int colon = item.lastIndexOf(':');
            if (item.startsWith("nl+tcp://") && colon > "nl+tcp://".length() && item.indexOf(']', colon) < 0) {
                port = item.substring(colon + 1);
                break;
            }
        }
        if (port == null) {
            return String.join(",", list);
        }
        String usb = "nl+tcp://127.0.0.1:" + port;
        list.remove(usb);
        list.add(0, usb);
        return String.join(",", list);
    }

    // ---- 悬浮控制台（用户调试路线） -------------------------------------------

    private boolean consoleOn;

    /**
     * 开启时启动 Safaia 接入（本机与游戏建立连接，收集日志、执行代码），并由 AgentService 显示悬浮窗；
     * 关闭时停止 Safaia。开关状态持久保存，agent 重启后恢复。
     */
    synchronized JSONObject setConsole(boolean enabled) {
        AgentPrefs.setConsoleEnabled(app, enabled);
        consoleOn = enabled;
        syncSafaia();
        ChangeListener listener = changeListener;
        if (listener != null) {
            handler.post(() -> listener.onConsoleChanged(enabled));
        }
        changed();
        try {
            return new JSONObject().put("ok", true).put("enabled", enabled);
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    private boolean safaiaOn;

    /**
     * Safaia（本机与游戏的日志、执行连接）在两种情况下运行：悬浮控制台开着（用户调试路线），
     * 或 AI 路线有游戏会话（PC 经 logs 读日志）。都不需要时停掉，省去持续的发现广播。停止不清空已收到的日志。
     */
    private void syncSafaia() {
        boolean wanted = consoleOn || sessionLive();
        if (wanted && !safaiaOn) {
            if (!NativeAgent.safaiaStart()) {
                Log.w(TAG, "safaia start failed " + NativeAgent.safaiaStatus());
            }
        } else if (!wanted && safaiaOn) {
            NativeAgent.safaiaStop();
        }
        safaiaOn = wanted;
    }

    synchronized boolean consoleEnabled() {
        return consoleOn;
    }

    private JSONObject consoleJson() throws JSONException {
        JSONObject console = new JSONObject()
                .put("enabled", consoleOn)
                .put("overlay_permission", android.provider.Settings.canDrawOverlays(app));
        if (consoleOn) {
            JSONObject status = new JSONObject(NativeAgent.safaiaStatus());
            JSONArray sessions = status.optJSONArray("sessions");
            int ready = 0;
            String client = null;
            for (int index = 0; sessions != null && index < sessions.length(); index++) {
                JSONObject item = sessions.optJSONObject(index);
                if (item != null && item.optBoolean("ready")) {
                    ready++;
                    client = item.optString("client", null);
                }
            }
            console.put("running", status.optBoolean("running"))
                    .put("connected", ready > 0)
                    .put("client", client)
                    .put("last_error", status.opt("last_error"));
        }
        return console;
    }

    /** 配对成功后原生链路会带回电脑签发的长期令牌：与当前端点一起保存，之后重启也能自动连上。 */
    private synchronized void collectIssuedPairing() {
        String pairing = NativeAgent.takeIssuedPairing();
        if (pairing == null || linkEndpoint == null) {
            return;
        }
        try {
            linkEndpoint = new JSONObject(pairing).getString("endpoint");
            presets = ConnectionPresets.from(new JSONObject(pairing));
            write(new File(app.getFilesDir(), LINK_SETTINGS), pairing);
            Log.i(TAG, "pc_link paired, long-term token saved for " + linkEndpoint);
        } catch (JSONException e) {
            Log.w(TAG, "cannot parse issued pairing");
        }
    }

    synchronized void disconnectPc() {
        NativeAgent.disconnectPc();
        presets = new ConnectionPresets();
        if (!new File(app.getFilesDir(), LINK_SETTINGS).delete()) {
            Log.i(TAG, "pc_link no saved settings");
        }
        linkEndpoint = null;
        updateLocks();
        changed();
    }

    /** 设备 ID：首次使用时随机生成并保存在私有目录，卸载重装后会变。不使用任何硬件标识。 */
    private String deviceId() {
        File file = new File(app.getFilesDir(), DEVICE_ID);
        String id = readText(file);
        if (id != null && id.matches("[0-9a-f]{16,64}")) {
            return id;
        }
        byte[] bytes = new byte[12];
        new SecureRandom().nextBytes(bytes);
        StringBuilder text = new StringBuilder();
        for (byte value : bytes) {
            text.append(String.format("%02x", value & 0xFF));
        }
        id = text.toString();
        write(file, id);
        return id;
    }

    // ---- PC 发起的请求（经原生链路，见 AgentBridge） ---------------------------

    /**
     * game.launch {world?, world_name?, reuse?}：reuse 时如果已有同一世界（未指定世界时任意世界）的活动会话，
     * 直接返回它，不重启游戏。game.stop：结束游戏进程。都在 control 线程上执行，完成后回复原生侧。
     */
    void handlePcRequest(long id, String method, JSONObject params) {
        handler.post(() -> {
            if ("runtime.gesture".equals(method)) {
                // 手势等待在单独的线程中，避免阻塞状态推送、停止游戏和取消动作。
                IGameClient target;
                synchronized (this) {
                    target = clientSession != null && params.optString("session").equals(clientSession)
                            && clientSession.equals(currentSessionId()) && sessionLive() ? gameClient : null;
                }
                if (target == null) {
                    NativeAgent.completeRequest(id, failure("game_not_running", "游戏会话已结束").toString());
                    return;
                }
                new Thread(() -> {
                    try {
                        NativeAgent.completeRequest(id, target.gesture(params.toString()));
                    } catch (RemoteException | RuntimeException error) {
                        NativeAgent.completeRequest(id, failure("game_not_running", "游戏手势调用失败").toString());
                    }
                }, "nl-gesture").start();
                return;
            }
            JSONObject result;
            try {
                switch (method) {
                    case "game.launch":
                        result = launchFromPc(params);
                        break;
                    case "game.stop":
                        result = stop();
                        break;
                    case "game.shot":
                        result = shot(params);
                        break;
                    default:
                        result = failure("invalid_argument", "未知方法 " + method);
                        break;
                }
            } catch (RuntimeException error) {
                Log.e(TAG, "pc_request " + method + " failed", error);
                result = failure("internal_error", String.valueOf(error.getMessage()));
            }
            NativeAgent.completeRequest(id, result.toString());
        });
    }

    /**
     * game.shot {scale?, format?, quality?}：让 :game 抓一帧写到 nl/outbox，返回 {name, width, height, format, bytes}；
     * PC 随后用 file.fetch 通道按 name 取回（取完手机上即删除）。
     */
    private JSONObject shot(JSONObject params) {
        IGameClient client;
        synchronized (this) {
            String current = currentSessionId();
            client = current != null && current.equals(clientSession) && sessionLive() ? gameClient : null;
        }
        if (client == null) {
            return failure("game_not_running", "游戏没有在运行");
        }
        String format = "jpg".equals(params.optString("format")) ? "jpg" : "png";
        File outbox = new File(app.getFilesDir(), "nl/outbox");
        if (!outbox.isDirectory() && !outbox.mkdirs()) {
            return failure("internal_error", "无法创建 " + outbox);
        }
        // 没被取走的旧截图（PC 中途断开等）：超过 10 分钟就清掉
        File[] old = outbox.listFiles();
        if (old != null) {
            for (File file : old) {
                if (System.currentTimeMillis() - file.lastModified() > 10 * 60_000L && !file.delete()) {
                    Log.w(TAG, "cannot delete " + file);
                }
            }
        }
        String name = "shot-" + System.currentTimeMillis() + "." + format;
        try {
            JSONObject result = new JSONObject(client.capture(params.toString(), new File(outbox, name).getAbsolutePath()));
            if (result.optBoolean("ok")) {
                result.put("name", name).put("format", format);
            }
            return result;
        } catch (android.os.RemoteException | JSONException e) {
            return failure("game_not_running", "游戏进程没有响应截图请求：" + e.getMessage());
        }
    }

    private synchronized JSONObject launchFromPc(JSONObject params) {
        if (params.optBoolean("reuse")) {
            JSONObject reuse = session("reusable", args("world", params.optString("world", "")));
            if (reuse != null) {
                try {
                    return reuse.put("ok", true);
                } catch (JSONException e) {
                    throw new IllegalStateException(e);
                }
            }
        }
        JSONObject runtime;
        try {
            runtime = runtimeJson();
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
        if (!runtime.optBoolean("installed") || !runtime.optBoolean("confirmed")) {
            return failure("needs_user_action", runtime.optBoolean("installed")
                    ? "手机上的 dev 版还没有确认使用：请在 NetherLink 的首次向导中确认"
                    : "手机上没有安装我的世界测试版（dev 版）");
        }
        JSONObject result = launch(GameLauncher.Request.fromJson(params.toString()));
        try {
            if (result.optBoolean("ok")) {
                result.put("reused", false).put("phase", PHASE_LAUNCHING).put("world_epoch", 0);
            }
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
        return result;
    }

    private String lastPublished;

    /** 推给 PC 的状态：dev 运行时、就绪条件（游戏会话由原生侧直接合并）。只在变化时推送。 */
    private void publishToPc(JSONObject snapshot) {
        try {
            JSONObject state = new JSONObject()
                    .put("runtime", snapshot.opt("runtime"))
                    .put("readiness", snapshot.opt("readiness"));
            String text = state.toString();
            if (!text.equals(lastPublished)) {
                lastPublished = text;
                NativeAgent.publishState(text);
            }
        } catch (JSONException e) {
            Log.w(TAG, "cannot publish state", e);
        }
    }

    // ---- 状态与推送 ----------------------------------------------------------

    synchronized JSONObject state() {
        try {
            JSONObject nativeStatus = new JSONObject(NativeAgent.status());
            JSONObject agent = new JSONObject()
                    .put("version", NativeAgent.version())
                    .put("abi", NativeAgent.abi())
                    .put("pid", Process.myPid())
                    .put("started_at", startedAt)
                    .put("runtime_port", runtimePort);
            JSONObject hub = new JSONObject()
                    .put("connected", nativeStatus.optBoolean("connected"))
                    .put("hello", nativeStatus.opt("hello"));
            JSONObject link = nativeStatus.optJSONObject("link");
            if (link == null) {
                link = new JSONObject().put("state", "idle");
            }
            if ("timed_out".equals(link.optString("state")) && linkEndpoint != null) {
                linkEndpoint = null;
                updateLocks();
            }
            link.put("configured", linkEndpoint != null);
            link.put("profile", presets.json());
            JSONObject runtime = runtimeJson();
            return new JSONObject()
                    .put("agent", agent)
                    .put("runtime", runtime)
                    .put("readiness", Readiness.evaluate(app, runtime.optBoolean("confirmed")))
                    .put("runtime_hub", hub)
                    .put("link", link)
                    .put("console", consoleJson())
                    .put("game", gameJson());
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    private static JSONObject gameJson() throws JSONException {
        JSONObject game = session("state", null);
        return game != null ? game : new JSONObject().put("phase", PHASE_NONE);
    }

    void register(IAgentListener listener) {
        listeners.register(listener);
        handler.post(() -> push(true));
    }

    void unregister(IAgentListener listener) {
        listeners.unregister(listener);
    }

    /** 原生会话状态变化（原生 io 线程上调用，立即返回）：在 control 线程上刷新保活锁与推送。 */
    void onSessionChanged() {
        handler.post(() -> {
            synchronized (AgentController.this) {
                updateLocks();
            }
            push(false);
        });
    }

    /** 状态有变化：推送给监听者并刷新通知（在 control 线程上执行）。 */
    void changed() {
        handler.post(() -> push(false));
    }

    private void scheduleTick() {
        handler.postDelayed(new Runnable() {
            @Override
            public void run() {
                // 链路状态在原生侧变化，没有回调：定期取回新签发的令牌并刷新
                collectIssuedPairing();
                push(false);
                handler.postDelayed(this, PUSH_INTERVAL_MS);
            }
        }, PUSH_INTERVAL_MS);
    }

    private void push(boolean force) {
        JSONObject snapshot = state();
        publishToPc(snapshot);
        String text = snapshot.toString();
        if (!force && text.equals(lastPushed)) {
            return;
        }
        lastPushed = text;
        ChangeListener listener = changeListener;
        if (listener != null) {
            listener.onStateChanged(snapshot);
        }
        int count = listeners.beginBroadcast();
        try {
            for (int index = 0; index < count; index++) {
                try {
                    listeners.getBroadcastItem(index).onStateChanged(text);
                } catch (RemoteException ignored) {
                    // 对方已经死亡，RemoteCallbackList 会自动移除
                }
            }
        } finally {
            listeners.finishBroadcast();
        }
    }

    // ---- 保活锁 --------------------------------------------------------------

    /** 游戏运行期间保持 CPU 唤醒；配置了 PC 链路时保持 Wi-Fi 高性能模式，避免省电造成的延迟尖峰。 */
    private void updateLocks() {
        syncSafaia();
        boolean gameActive = sessionLive();
        if (gameActive && !gameWakeLock.isHeld()) {
            gameWakeLock.acquire();
        } else if (!gameActive && gameWakeLock.isHeld()) {
            gameWakeLock.release();
        }
        boolean linkConfigured = linkEndpoint != null;
        if (linkConfigured && !wifiLock.isHeld()) {
            wifiLock.acquire();
        } else if (!linkConfigured && wifiLock.isHeld()) {
            wifiLock.release();
        }
    }

    // ---- 工具 ----------------------------------------------------------------

    static JSONObject failure(String code, String message) {
        try {
            return new JSONObject().put("ok", false)
                    .put("error", new JSONObject().put("code", code).put("message", message));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    static String readText(File file) {
        if (!file.isFile()) {
            return null;
        }
        try {
            return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8).trim();
        } catch (IOException e) {
            return null;
        }
    }

    static JSONObject readJson(File file) {
        String text = readText(file);
        if (text == null || text.isEmpty()) {
            return null;
        }
        try {
            return new JSONObject(text);
        } catch (JSONException e) {
            Log.w(TAG, "ignoring malformed " + file);
            return null;
        }
    }

    static boolean write(File file, String text) {
        File parent = file.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            Log.w(TAG, "cannot create " + parent);
            return false;
        }
        File temporary = new File(file.getPath() + ".tmp");
        try (FileOutputStream stream = new FileOutputStream(temporary)) {
            stream.write(text.getBytes(StandardCharsets.UTF_8));
            stream.getFD().sync();
        } catch (IOException e) {
            Log.w(TAG, "cannot write " + file, e);
            return false;
        }
        if (!temporary.renameTo(file)) {
            Log.w(TAG, "cannot rename " + temporary);
            return false;
        }
        return true;
    }
}
