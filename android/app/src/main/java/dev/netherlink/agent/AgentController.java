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
 * :agent 进程的控制中心：游戏会话的生命周期、状态快照与推送、保活锁、PC 链路设置。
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
    private static final String SESSION_FILE = "agent/session.json";
    private static final String LINK_SETTINGS = "pc-link.json";
    private static final String DEVICE_ID = "device-id.txt";

    private static final long LAUNCH_WATCHDOG_MS = 60_000;
    private static final long REATTACH_GRACE_MS = 20_000;
    private static final long STOP_FALLBACK_MS = 3_000;
    private static final long PUSH_INTERVAL_MS = 1_000;
    private static final long RUNTIME_CACHE_MS = 5_000;
    private static final int MAX_EVENTS = 60;

    static final String PHASE_NONE = "none";
    static final String PHASE_LAUNCHING = "launching";   // 已发出启动，游戏进程尚未登记
    static final String PHASE_REATTACHING = "reattaching"; // agent 重启后等待游戏重新登记
    static final String PHASE_LOADING = "loading";       // 游戏进程已登记，尚未进入世界
    static final String PHASE_IN_WORLD = "in_world";
    static final String PHASE_EXITED = "exited";

    /** 一次游戏会话。字段只在持有 AgentController 锁时访问。 */
    static final class GameSession {
        String id;
        String dir;
        String worldId;
        String worldName;
        String phase = PHASE_NONE;
        int pid;
        long startedAt;
        long attachedAt;
        int worldEpoch;
        int attaches;
        String token;
        String lastStage;
        String resumePhase; // agent 重启前的阶段：游戏重新登记后恢复
        boolean stopRequested;
        JSONObject exit;
        IGameClient client;
        IBinder.DeathRecipient death;
        boolean runtimeInstalled; // 本会话装好了游戏内运行时：进出世界以 runtime.world 为准（见 onGameEvent）
        final ArrayDeque<JSONObject> events = new ArrayDeque<>();

        boolean live() {
            return !PHASE_NONE.equals(phase) && !PHASE_EXITED.equals(phase);
        }

        JSONObject toJson(boolean withEvents) throws JSONException {
            JSONObject json = new JSONObject()
                    .put("session", id)
                    .put("dir", dir)
                    .put("world_id", worldId)
                    .put("world_name", worldName)
                    .put("phase", phase)
                    .put("pid", pid)
                    .put("started_at", startedAt)
                    .put("attached_at", attachedAt)
                    .put("world_epoch", worldEpoch)
                    .put("attaches", attaches)
                    .put("stage", lastStage)
                    .put("exit", exit);
            if (withEvents) {
                json.put("events", new JSONArray(events));
            }
            return json;
        }

        static GameSession fromJson(JSONObject json) {
            GameSession session = new GameSession();
            session.id = json.optString("session", null);
            session.dir = json.optString("dir", null);
            session.worldId = json.optString("world_id", null);
            session.worldName = json.optString("world_name", null);
            session.phase = json.optString("phase", PHASE_NONE);
            session.pid = json.optInt("pid");
            session.startedAt = json.optLong("started_at");
            session.attachedAt = json.optLong("attached_at");
            session.worldEpoch = json.optInt("world_epoch");
            session.attaches = json.optInt("attaches");
            session.lastStage = json.optString("stage", null);
            session.exit = json.optJSONObject("exit");
            JSONArray events = json.optJSONArray("events");
            for (int index = 0; events != null && index < events.length(); index++) {
                JSONObject event = events.optJSONObject(index);
                if (event != null) {
                    session.events.addLast(event);
                }
            }
            return session;
        }
    }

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
    private GameSession session;
    private ChangeListener changeListener;
    private String lastPushed;
    private DevRuntime.Info runtimeCache;
    private String runtimeError;
    private long runtimeCachedAt;
    private String linkEndpoint;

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
            connectPc(saved.optString("endpoint"), saved.optString("token"), false);
        }
        scheduleTick();
        changed();
        return runtimePort;
    }

    private void restoreSession() {
        JSONObject saved = readJson(new File(app.getFilesDir(), SESSION_FILE));
        if (saved == null) {
            return;
        }
        GameSession restored = GameSession.fromJson(saved);
        if (restored.id == null) {
            return;
        }
        session = restored;
        if (!restored.live()) {
            return;
        }
        // 游戏进程已经不在（例如应用被更新、整个应用被结束）：直接判定会话结束，不必等待
        if (GameLauncher.findGamePid(app) <= 0) {
            addEvent(session, "agent_restarted", null);
            finishExit(session, "lost", "后台服务重启时游戏已经结束", null);
            return;
        }
        // agent 重启时游戏还在：它的绑定会让它很快重新登记；等不到就判定游戏已随 agent 一起结束
        session.resumePhase = PHASE_LAUNCHING.equals(restored.phase) ? PHASE_LOADING : restored.phase;
        session.phase = PHASE_REATTACHING;
        addEvent(session, "agent_restarted", null);
        final String id = restored.id;
        handler.postDelayed(() -> {
            synchronized (AgentController.this) {
                if (session != null && id.equals(session.id) && PHASE_REATTACHING.equals(session.phase)) {
                    finishExit(session, "lost", "agent 重启后游戏没有重新连接", null);
                }
            }
        }, REATTACH_GRACE_MS);
        updateLocks();
    }

    // ---- 游戏生命周期 --------------------------------------------------------

    synchronized JSONObject launch(GameLauncher.Request request) {
        if (session != null && session.live()) {
            // 新的启动替换旧会话：旧进程由 GameLauncher 结束，旧会话按"被替换"收尾
            GameSession previous = session;
            unlinkClient(previous);
            finishExit(previous, "replaced", "被新的启动替换", null);
        }
        JSONObject result = GameLauncher.launch(app, request);
        if (!result.optBoolean("ok")) {
            changed();
            return result;
        }
        GameSession next = new GameSession();
        next.id = result.optString("session");
        next.dir = result.optString("session_dir");
        next.worldId = result.optString("world_id");
        next.worldName = result.optString("world_name");
        next.token = result.optString("runtime_token", null);
        next.phase = PHASE_LAUNCHING;
        next.startedAt = System.currentTimeMillis();
        addEvent(next, "launch_requested", null);
        session = next;
        result.remove("runtime_token"); // 令牌只留在 agent 与游戏之间
        persist();
        updateLocks();
        final String id = next.id;
        handler.postDelayed(() -> checkLaunch(id), LAUNCH_WATCHDOG_MS);
        changed();
        return result;
    }

    private synchronized void checkLaunch(String id) {
        if (session == null || !id.equals(session.id) || !PHASE_LAUNCHING.equals(session.phase)) {
            return;
        }
        if (GameLauncher.findGamePid(app) <= 0) {
            finishExit(session, "failed_to_start", "游戏进程没有启动或已退出，且未连接 agent", null);
        } else {
            addEvent(session, "launch_slow", null);
            changed();
        }
    }

    synchronized JSONObject stop() {
        try {
            if (session == null || !session.live()) {
                return new JSONObject().put("ok", true).put("stopped", false);
            }
            session.stopRequested = true;
            addEvent(session, "stop_requested", null);
            GameLauncher.killGameProcess(app);
            final GameSession target = session;
            if (target.client == null) {
                finishExit(target, "stopped", "已停止", null);
            } else {
                handler.postDelayed(() -> {
                    synchronized (AgentController.this) {
                        if (target.live()) {
                            unlinkClient(target);
                            finishExit(target, "stopped", "已停止", null);
                        }
                    }
                }, STOP_FALLBACK_MS);
            }
            changed();
            return new JSONObject().put("ok", true).put("stopped", true).put("session", target.id);
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    /** :game 登记。返回运行时接入点；会话未知时（例如 agent 重启且记录丢失）按游戏报告的会话接管。 */
    synchronized JSONObject attachGame(String sessionId, int pid, IGameClient client) {
        try {
            if (runtimePort <= 0) {
                NativeAgent.setDataDirs(app);
                runtimePort = NativeAgent.start();
                if (runtimePort <= 0) {
                    return failure("internal_error", "运行时接入点未能启动");
                }
            }
            if (session == null || !sessionId.equals(session.id) || PHASE_EXITED.equals(session.phase)) {
                if (session != null && session.live()) {
                    unlinkClient(session);
                    finishExit(session, "replaced", "另一个游戏进程登记了新的会话", null);
                }
                GameSession adopted = new GameSession();
                adopted.id = sessionId;
                adopted.startedAt = System.currentTimeMillis();
                addEvent(adopted, "adopted", null);
                session = adopted;
            }
            GameSession current = session;
            unlinkClient(current);
            if (current.token == null) {
                current.token = NativeAgent.openRuntimeSession(); // agent 重启后：新的接入点，旧令牌已失效
            }
            current.pid = pid;
            current.client = client;
            current.attachedAt = System.currentTimeMillis();
            current.attaches++;
            if (PHASE_REATTACHING.equals(current.phase) && current.resumePhase != null) {
                current.phase = current.resumePhase;
                current.resumePhase = null;
            } else if (PHASE_LAUNCHING.equals(current.phase) || PHASE_REATTACHING.equals(current.phase)
                    || PHASE_NONE.equals(current.phase)) {
                current.phase = PHASE_LOADING;
            }
            addEvent(current, current.attaches == 1 ? "game_attached" : "game_reattached", null);
            final GameSession target = current;
            IBinder.DeathRecipient death = () -> onGameDied(target);
            try {
                client.asBinder().linkToDeath(death, 0);
                current.death = death;
            } catch (RemoteException e) {
                // 登记过程中游戏已经退出
                finishExit(current, "died", "游戏进程在登记时退出", null);
                return failure("game_not_running", "游戏进程已退出");
            }
            persist();
            updateLocks();
            changed();
            return new JSONObject().put("ok", true).put("port", runtimePort).put("token", current.token);
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    /**
     * 游戏内运行时报告进出世界（每个 tick 采样 clientlevel 的 level_id，变化时通知，重连时补发）。
     * 进入世界：阶段改为 in_world，world_epoch 加一（重载存档后调用方等它变大）；离开世界：回到 loading。
     * agent 重启后等待游戏重新登记时（reattaching）不处理，登记会恢复原来的阶段。
     */
    void onRuntimeWorld(boolean inWorld, String levelId) {
        handler.post(() -> {
            synchronized (AgentController.this) {
                if (session == null || !session.live() || PHASE_REATTACHING.equals(session.phase)) {
                    return;
                }
                JSONObject detail = null;
                try {
                    detail = new JSONObject().put("level_id", levelId);
                } catch (JSONException ignored) {
                    // 不影响阶段更新
                }
                if (inWorld && !PHASE_IN_WORLD.equals(session.phase)) {
                    session.phase = PHASE_IN_WORLD;
                    session.worldEpoch++;
                    addEvent(session, "world_entered", detail);
                } else if (!inWorld && PHASE_IN_WORLD.equals(session.phase)) {
                    session.phase = PHASE_LOADING;
                    addEvent(session, "world_left", detail);
                } else {
                    return;
                }
                persist();
                changed();
            }
        });
    }

    synchronized void onGameEvent(String sessionId, String stage, String detailJson) {
        if (session == null || !session.id.equals(sessionId) || stage == null) {
            return;
        }
        JSONObject detail = null;
        if (detailJson != null) {
            try {
                detail = new JSONObject(detailJson);
            } catch (JSONException ignored) {
                // 非 JSON 的细节忽略
            }
        }
        // 每帧级别的请求记录不进入时间线
        if (!stage.startsWith("py_") && !stage.equals("screen")) {
            addEvent(session, stage, detail);
        }
        session.lastStage = stage;
        if ("runtime_installed".equals(stage)) {
            session.runtimeInstalled = true;
        }
        // 有游戏内运行时时，阶段只以它的 runtime.world 为准：它等玩家加载完成才报告进入世界，
        // 而宿主的 offline_world_entered 在 level_id 有效时就到了（比加载完成早 10–15 秒），只留作时间线证据。
        // 没有运行时（例如安装失败）时仍用它推进阶段。
        if ("offline_world_entered".equals(stage) && !session.runtimeInstalled && !PHASE_IN_WORLD.equals(session.phase)) {
            // 运行时的 runtime.world 可能先到（见 onRuntimeWorld）：同一次进入世界只计一次
            session.phase = PHASE_IN_WORLD;
            session.worldEpoch++;
            persist();
        }
        changed();
    }

    private void onGameDied(GameSession target) {
        synchronized (this) {
            if (!target.live()) {
                return;
            }
            target.client = null;
            target.death = null;
            if (target.stopRequested) {
                finishExit(target, "stopped", "已停止", null);
                return;
            }
            finishExit(target, "died", "游戏进程退出", null);
        }
        // 系统的退出记录可能稍后才可读
        final int pid = target.pid;
        handler.postDelayed(() -> enrichExit(target, pid), 800);
    }

    private void enrichExit(GameSession target, int pid) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R || pid <= 0) {
            return;
        }
        ActivityManager manager = app.getSystemService(ActivityManager.class);
        List<ApplicationExitInfo> infos = manager.getHistoricalProcessExitReasons(app.getPackageName(), pid, 1);
        if (infos.isEmpty()) {
            return;
        }
        ApplicationExitInfo info = infos.get(0);
        synchronized (this) {
            if (target.exit == null) {
                return;
            }
            try {
                target.exit.put("system_reason", exitReasonName(info.getReason()))
                        .put("system_description", info.getDescription())
                        .put("status", info.getStatus())
                        .put("importance", info.getImportance());
            } catch (JSONException ignored) {
                // 同上
            }
            persist();
            changed();
        }
    }

    private void finishExit(GameSession target, String reason, String message, JSONObject detail) {
        target.phase = PHASE_EXITED;
        try {
            target.exit = new JSONObject().put("reason", reason).put("message", message)
                    .put("at", System.currentTimeMillis()).put("detail", detail);
        } catch (JSONException ignored) {
            // 同上
        }
        addEvent(target, "exited", target.exit);
        if (target == session) {
            persist();
            updateLocks();
            changed();
        }
    }

    private void unlinkClient(GameSession target) {
        if (target.client != null && target.death != null) {
            try {
                target.client.asBinder().unlinkToDeath(target.death, 0);
            } catch (RuntimeException ignored) {
                // 已经死亡
            }
        }
        target.client = null;
        target.death = null;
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
            if (!info.supported) {
                return failure("runtime_version_unsupported", "dev 版 " + info.versionName + " 尚未适配");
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
                .put("supported", info.supported)
                .put("engine_present", info.engineLibraryPresent)
                .put("confirmed", DevRuntime.isConfirmed(app, info));
    }

    // ---- PC 链路设置 ---------------------------------------------------------

    /**
     * save=true：token 是长期令牌，连接请求被接受就保存。
     * save=false：token 是配对码或一次性令牌，只有电脑签发长期令牌后才保存（见 collectIssuedToken），
     * 配对失败不会留下一个以后注定被拒绝的设置。
     */
    synchronized JSONObject connectPc(String endpoint, String token, boolean save) {
        if (endpoint == null || endpoint.isEmpty() || token == null || token.isEmpty()) {
            return failure("invalid_argument", "需要 endpoint 与 token");
        }
        String deviceName = Build.MANUFACTURER + " " + Build.MODEL;
        String raw = NativeAgent.connectPc(endpoint, token, deviceId(), deviceName);
        Log.i(TAG, "pc_link " + raw);
        try {
            JSONObject result = new JSONObject(raw);
            if (result.optBoolean("ok") && save) {
                write(new File(app.getFilesDir(), LINK_SETTINGS),
                        new JSONObject().put("endpoint", endpoint).put("token", token).toString());
            }
            if (result.optBoolean("ok")) {
                linkEndpoint = endpoint;
            }
            updateLocks();
            changed();
            return result;
        } catch (JSONException e) {
            return failure("internal_error", "agent 返回了无法解析的结果");
        }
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
        boolean wanted = consoleOn || (session != null && session.live());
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
    private synchronized void collectIssuedToken() {
        String token = NativeAgent.takeIssuedToken();
        if (token == null || linkEndpoint == null) {
            return;
        }
        try {
            write(new File(app.getFilesDir(), LINK_SETTINGS),
                    new JSONObject().put("endpoint", linkEndpoint).put("token", token).toString());
            Log.i(TAG, "pc_link paired, long-term token saved for " + linkEndpoint);
        } catch (JSONException e) {
            Log.w(TAG, "cannot save issued token", e);
        }
    }

    synchronized void disconnectPc() {
        NativeAgent.disconnectPc();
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
            client = session != null && session.live() ? session.client : null;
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
        String world = params.optString("world", "");
        if (params.optBoolean("reuse") && session != null && session.live()
                && (world.isEmpty() || world.equals(session.worldId))) {
            try {
                return new JSONObject().put("ok", true).put("reused", true)
                        .put("session", session.id).put("world_id", session.worldId)
                        .put("world_name", session.worldName).put("phase", session.phase)
                        .put("world_epoch", session.worldEpoch);
            } catch (JSONException e) {
                throw new IllegalStateException(e);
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

    /** 推给 PC 的状态：游戏会话（含时间线）、dev 运行时、就绪条件。只在变化时推送。 */
    private void publishToPc(JSONObject snapshot) {
        try {
            JSONObject state = new JSONObject()
                    .put("game", snapshot.opt("game"))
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
            link.put("configured", linkEndpoint != null);
            JSONObject runtime = runtimeJson();
            return new JSONObject()
                    .put("agent", agent)
                    .put("runtime", runtime)
                    .put("readiness", Readiness.evaluate(app, runtime.optBoolean("confirmed")))
                    .put("runtime_hub", hub)
                    .put("link", link)
                    .put("console", consoleJson())
                    .put("game", session != null ? session.toJson(true) : new JSONObject().put("phase", PHASE_NONE));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    void register(IAgentListener listener) {
        listeners.register(listener);
        handler.post(() -> push(true));
    }

    void unregister(IAgentListener listener) {
        listeners.unregister(listener);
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
                collectIssuedToken();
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
        boolean gameActive = session != null && session.live();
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

    // ---- 持久化 --------------------------------------------------------------

    private void persist() {
        if (session == null) {
            return;
        }
        try {
            write(new File(app.getFilesDir(), SESSION_FILE), session.toJson(true).toString()); // 时间线随会话保存，agent 重启后仍可查看
        } catch (JSONException e) {
            Log.w(TAG, "cannot serialize session", e);
        }
    }

    private static void addEvent(GameSession target, String stage, JSONObject detail) {
        try {
            target.events.addLast(new JSONObject().put("t", System.currentTimeMillis()).put("stage", stage).put("detail", detail));
        } catch (JSONException ignored) {
            // 同上
        }
        while (target.events.size() > MAX_EVENTS) {
            target.events.removeFirst();
        }
    }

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

    static void write(File file, String text) {
        File parent = file.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            Log.w(TAG, "cannot create " + parent);
            return;
        }
        File temporary = new File(file.getPath() + ".tmp");
        try (FileOutputStream stream = new FileOutputStream(temporary)) {
            stream.write(text.getBytes(StandardCharsets.UTF_8));
            stream.getFD().sync();
        } catch (IOException e) {
            Log.w(TAG, "cannot write " + file, e);
            return;
        }
        if (!temporary.renameTo(file)) {
            Log.w(TAG, "cannot rename " + temporary);
        }
    }
}
