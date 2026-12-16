package dev.netherlink.game;

import android.app.Activity;
import android.os.SystemClock;

import com.facebook.react.bridge.Callback;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * 离线进世界：跳过网易 SDK 初始化与登录后，在引擎就绪时经 Python 桥依次执行
 * 探测 → 安装运行时 → 创建/进入离线世界 → 确认已进入世界（不隐藏启动器界面：退出世界后应回到正常菜单）。
 *
 * 由 NlGameActivity.tick()（引擎每帧回调）驱动；同一时刻只有一个请求在途，
 * 每个请求与结果都写入启动证据。
 */
final class OfflineLauncher {
    private static final long RETRY_DELAY_MS = 1_000;
    /** Reject 码 -1：引擎尚未就绪，调用没有执行，可安全重试（不计入 Step.maxAttempts）。 */
    private static final int REJECT_NOT_READY = -1;
    private static final int MAX_NOT_READY_RETRIES = 60;
    // 其他 Reject 码（实测 -4）是 Python 执行时抛出异常：代码已经执行过，按失败处理，不可重复的步骤不重试。
    private static final int MAX_RESULT_CHARS = 2_000;

    private static final class Step {
        final String name;
        String message; // install_runtime 在 agent 改换接入点时会被重写
        final int maxAttempts;
        final boolean optional;
        final boolean requireTrue; // 结果必须为 true（否则只要求不是 false）

        Step(String name, String message, int maxAttempts, boolean optional, boolean requireTrue) {
            this.name = name;
            this.message = message;
            this.maxAttempts = maxAttempts;
            this.optional = optional;
            this.requireTrue = requireTrue;
        }
    }

    private final String enginePath;
    private final List<Step> steps = new ArrayList<>();
    private volatile boolean engineReady;
    private boolean bridgeFailed;
    private boolean inFlight;
    private boolean finished;
    private int index;
    private int attempts;
    private int rejections;
    private long nextAttemptAt;
    private String lastScreen;

    // 游戏内运行时（_netherlink）：安装后由 tick 周期性调用 pump()，在游戏的 Python 主线程执行客户端任务
    private static final long PUMP_INTERVAL_MS = 30;
    private static final String PUMP_MESSAGE;
    static {
        try {
            PUMP_MESSAGE = eval("__import__('_netherlink').pump()");
        } catch (JSONException e) {
            throw new ExceptionInInitializerError(e);
        }
    }
    private volatile boolean runtimeInstalled;
    private boolean pumpInFlight;

    // 运行时接入点：agent 重启后由 AgentLink 送来新的端口与令牌（retarget）
    private Step installStep;
    private String runtimeScriptPath;
    private String sessionName;
    private JSONArray dataRoots;
    private JSONObject startWorld;
    private boolean runtimeInstallDone;
    private int retargetPort;
    private String retargetToken;
    private boolean retargetInFlight;
    private long nextPumpAt;
    private int pumpFailures;

    private OfflineLauncher(String enginePath) {
        this.enginePath = enginePath;
    }

    /**
     * @param syncState PC 同步来的、要启用的包（agent 的 sync.commit 写入）；进世界脚本每次执行时读取，
     *                  所以同步后重进存档就会带上新的包列表
     */
    static OfflineLauncher create(String enginePath, File[] dataRoots, File sessionDir, File syncState, String worldId, String worldName,
                                  String debugScript, int runtimePort, String runtimeToken)
            throws IOException, JSONException {
        OfflineLauncher launcher = new OfflineLauncher(enginePath);
        File script = new File(sessionDir, "start_world.py");
        try (FileOutputStream out = new FileOutputStream(script)) {
            out.write(START_WORLD_SCRIPT.getBytes(StandardCharsets.UTF_8));
        }
        JSONObject config = new JSONObject()
                .put("world_id", worldId)
                .put("world_name", worldName)
                .put("resource_packs", new JSONArray())
                .put("behavior_packs", new JSONArray());
        JSONArray roots = new JSONArray();
        for (File root : dataRoots) {
            if (root != null) {
                roots.put(root.getAbsolutePath());
            }
        }
        JSONObject globals = new JSONObject()
                .put("DATA_ROOTS", roots)
                .put("SESSION_DIR", sessionDir.getAbsolutePath())
                .put("SYNC_STATE", syncState.getAbsolutePath())
                .put("NL_CONFIG", config);

        launcher.steps.add(new Step("probe", eval("True"), 60, false, true));
        if (runtimePort > 0 && runtimeToken != null) {
            // 在进入任何世界之前安装运行时：Python 虚拟机全局存在，模块不随世界回收
            File runtimeScript = new File(sessionDir, "nl_runtime.py");
            try (InputStream in = OfflineLauncher.class.getClassLoader().getResourceAsStream("netherlink/nl_runtime.py");
                 FileOutputStream out = new FileOutputStream(runtimeScript)) {
                if (in == null) {
                    throw new IOException("nl_runtime.py is missing from the host APK");
                }
                byte[] buffer = new byte[16 * 1024]; // InputStream.transferTo 要 API 33
                for (int n; (n = in.read(buffer)) > 0; ) {
                    out.write(buffer, 0, n);
                }
            }
            launcher.runtimeScriptPath = runtimeScript.getAbsolutePath();
            launcher.dataRoots = roots;
            // 重载存档时运行时要重新进入同一个世界：安卓版没有 restart_local_game，只能退出后再执行一次进世界脚本
            launcher.startWorld = new JSONObject().put("script", script.getAbsolutePath()).put("globals", globals);
            launcher.sessionName = sessionDir.getName();
            launcher.installStep = new Step("install_runtime",
                    launcher.installMessage(runtimePort, runtimeToken), 1, false, false);
            launcher.steps.add(launcher.installStep);
            // 运行时优先挂在原生全局 tick（notify on_tick_update）上；只有失败时才由宿主周期性 pump
            launcher.steps.add(new Step("runtime_sources", eval(
                    "{'tick': __import__('_netherlink').RUNTIME.tick_source, 'server': __import__('_netherlink').RUNTIME.server_source}"),
                    3, false, false));
        }
        // play_world 不可重复提交：只尝试一次
        launcher.steps.add(new Step("start_world", rpc("__builtin__", "execfile",
                new JSONArray().put(script.getAbsolutePath()).put(globals)), 1, false, false));
        launcher.steps.add(new Step("confirm_in_world", eval(IN_WORLD_EXPRESSION), 300, false, true));
        if (debugScript != null) {
            // 仅 debug 构建会传入：进世界后执行一次开发用脚本，结果由脚本自行写入 OUT
            launcher.steps.add(new Step("debug_script", rpc("__builtin__", "execfile", new JSONArray()
                    .put(debugScript).put(new JSONObject().put("OUT", debugScript + ".json"))), 1, true, false));
        }
        return launcher;
    }

    private String installMessage(int port, String token) throws JSONException {
        JSONObject runtimeConfig = new JSONObject()
                .put("port", port)
                .put("token", token)
                .put("session", sessionName)
                .put("data_roots", dataRoots != null ? dataRoots : new JSONArray()) // 运行时据此找到行为包里的脚本（热更）
                .put("start_world", startWorld != null ? startWorld : JSONObject.NULL);
        return rpc("__builtin__", "execfile", new JSONArray()
                .put(runtimeScriptPath)
                .put(new JSONObject().put("NL_RUNTIME_CONFIG", runtimeConfig)));
    }

    /**
     * agent 给出的运行时接入点（AgentLink 每次登记后调用，任意线程）。
     * 运行时尚未安装：直接改写安装参数；已安装：在下一次 tick 中让运行时改连（_netherlink.retarget）。
     */
    synchronized void retarget(int port, String token) {
        if (installStep == null || port <= 0 || token == null) {
            return;
        }
        if (!runtimeInstallDone) {
            try {
                installStep.message = installMessage(port, token);
            } catch (JSONException e) {
                Bootstrap.record("runtime_retarget_failed", Bootstrap.error(e));
            }
            return;
        }
        retargetPort = port;
        retargetToken = token;
    }

    private void sendRetarget(Activity activity) {
        if (retargetToken == null || retargetInFlight || !runtimeInstallDone) {
            return;
        }
        final int port = retargetPort;
        final String token = retargetToken;
        String message;
        try {
            // 令牌是 agent 生成的十六进制串，可以直接放进 Python 字面量；与其他步骤一样经 eval 调用
            if (!token.matches("[0-9a-f]{1,128}")) {
                throw new JSONException("unexpected runtime token format");
            }
            message = eval("__import__('_netherlink').retarget(" + port + ", '" + token + "')");
        } catch (JSONException e) {
            retargetToken = null;
            Bootstrap.record("runtime_retarget_failed", Bootstrap.error(e));
            return;
        }
        retargetInFlight = true;
        try {
            EngineBridge.call(activity, message, new Callback((code, result, rejected) -> onRetargeted(port, token, code, rejected)));
        } catch (Throwable error) {
            retargetInFlight = false;
            retargetToken = null;
            Bootstrap.record("runtime_retarget_failed", Bootstrap.error(error));
        }
    }

    private synchronized void onRetargeted(int port, String token, int code, boolean rejected) {
        retargetInFlight = false;
        if (rejected && code == REJECT_NOT_READY) {
            return; // 引擎暂时不能执行：下一次 tick 重试
        }
        if (token.equals(retargetToken) && port == retargetPort) {
            retargetToken = null;
        }
        Bootstrap.record(rejected ? "runtime_retarget_failed" : "runtime_retargeted",
                Bootstrap.detail("port", port, "code", code));
    }

    /** setRuntimeMsg 回调：识别引擎就绪，并把界面切换记为证据。 */
    void onRuntimeMessage(String message) {
        if (message == null) {
            return;
        }
        if (!engineReady && message.contains("engineIsReady")) {
            engineReady = true;
            Bootstrap.record("engine_ready");
        }
        try {
            JSONObject status = new JSONObject(message);
            String screen = status.optString("top_screen", null);
            if (screen != null && !screen.equals(lastScreen)) {
                lastScreen = screen;
                Bootstrap.record("screen", Bootstrap.detail("top_screen", screen));
            }
        } catch (JSONException ignored) {
            // 非 JSON 的运行时消息
        }
    }

    synchronized void tick(Activity activity) {
        pumpRuntime(activity);
        sendRetarget(activity);
        if (!engineReady || finished || bridgeFailed || inFlight || SystemClock.uptimeMillis() < nextAttemptAt) {
            return;
        }
        try {
            EngineBridge.initialize(enginePath);
        } catch (Throwable error) {
            bridgeFailed = true;
            Bootstrap.record("python_bridge_failed", Bootstrap.error(error));
            return;
        }
        Step step = steps.get(index);
        inFlight = true;
        int attempt = attempts + 1;
        if (attempt == 1 && rejections == 0 || attempt % 10 == 0) {
            Bootstrap.record("py_request", Bootstrap.detail("step", step.name, "attempt", attempt));
        }
        try {
            EngineBridge.call(activity, step.message,
                    new Callback((code, result, rejected) -> onResult(step, code, result, rejected)));
        } catch (Throwable error) {
            inFlight = false;
            finished = true;
            Bootstrap.record("py_request_failed", Bootstrap.detail("step", step.name, "error", Bootstrap.error(error)));
        }
    }

    private void pumpRuntime(Activity activity) {
        if (!runtimeInstalled || pumpInFlight || SystemClock.uptimeMillis() < nextPumpAt) {
            return;
        }
        pumpInFlight = true;
        nextPumpAt = SystemClock.uptimeMillis() + PUMP_INTERVAL_MS;
        try {
            EngineBridge.call(activity, PUMP_MESSAGE, new Callback((code, result, rejected) -> onPumped(code, rejected)));
        } catch (Throwable error) {
            pumpInFlight = false;
            runtimeInstalled = false;
            Bootstrap.record("runtime_pump_failed", Bootstrap.error(error));
        }
    }

    private synchronized void onPumped(int code, boolean rejected) {
        pumpInFlight = false;
        if (rejected && code != REJECT_NOT_READY) {
            pumpFailures++;
            if (pumpFailures == 1 || pumpFailures % 100 == 0) {
                Bootstrap.record("runtime_pump_error", Bootstrap.detail("code", code, "failures", pumpFailures));
            }
        }
    }

    private synchronized void onResult(Step step, int code, String result, boolean rejected) {
        inFlight = false;
        if (rejected && code == REJECT_NOT_READY) {
            rejections++;
            if (rejections == 1 || rejections % 10 == 0) {
                Bootstrap.record("py_not_ready", Bootstrap.detail("step", step.name, "retries", rejections));
            }
            if (rejections >= MAX_NOT_READY_RETRIES) {
                finished = true;
                Bootstrap.record("offline_launch_failed", Bootstrap.detail("step", step.name, "not_ready_retries", rejections));
            } else {
                nextAttemptAt = SystemClock.uptimeMillis() + RETRY_DELAY_MS;
            }
            return;
        }
        if (rejected) {
            result = "{\"python_error\":" + code + "}";
        }
        attempts++;
        Object ret = null;
        boolean hasRet = false;
        try {
            JSONObject value = new JSONObject(result);
            hasRet = value.has("ret");
            ret = value.opt("ret");
        } catch (JSONException | NullPointerException ignored) {
            // 结果不是 JSON
        }
        boolean accepted = code == 0 && hasRet
                && (step.requireTrue ? Boolean.TRUE.equals(ret) : !Boolean.FALSE.equals(ret));
        boolean lastAttempt = attempts >= step.maxAttempts;
        if (accepted || lastAttempt || attempts == 1) {
            Bootstrap.record("py_result", Bootstrap.detail("step", step.name, "attempt", attempts, "code", code,
                    "accepted", accepted, "result", truncate(result)));
        }
        if (accepted || (step.optional && lastAttempt)) {
            index++;
            attempts = 0;
            rejections = 0;
            if (step.name.equals("install_runtime")) {
                runtimeInstallDone = true;
            }
            if (step.name.equals("confirm_in_world")) {
                Bootstrap.record("offline_world_entered");
            }
            if (step.name.equals("runtime_sources")) {
                JSONObject sources = ret instanceof JSONObject ? (JSONObject) ret : new JSONObject();
                String tick = sources.optString("tick");
                runtimeInstalled = !"notify".equals(tick); // 原生 tick 可用时宿主不再 pump
                Bootstrap.record("runtime_installed", Bootstrap.detail("tick_source", tick,
                        "server_source", sources.optString("server"), "host_pump", runtimeInstalled));
            }
            if (index >= steps.size()) {
                finished = true;
            }
            return;
        }
        if (lastAttempt) {
            finished = true;
            Bootstrap.record("offline_launch_failed", Bootstrap.detail("step", step.name, "attempts", attempts));
            return;
        }
        nextAttemptAt = SystemClock.uptimeMillis() + RETRY_DELAY_MS;
    }

    private static String truncate(String text) {
        if (text == null) {
            return null;
        }
        return text.length() <= MAX_RESULT_CHARS ? text : text.substring(0, MAX_RESULT_CHARS) + "…";
    }

    private static String eval(String expression) throws JSONException {
        return rpc("__builtin__", "eval", new JSONArray().put(expression));
    }

    private static String rpc(String module, String function, JSONArray args) throws JSONException {
        return new JSONObject()
                .put("module_name", module)
                .put("func_name", function)
                .put("args", args)
                .put("use_instance", false)
                .toString();
    }

    private static final String IN_WORLD_EXPRESSION =
            "__import__('clientlevel').get_level_id() not in (None, -1, '-1')";

    /** 游戏内 Python 2：不存在时创建创造模式、允许作弊的离线世界，然后以离线玩家进入。 */
    private static final String START_WORLD_SCRIPT = String.join("\n",
            "# coding: utf-8",
            "# Generated by NetherLink. Runs inside the game's Python 2 via nativeJsCall execfile.",
            "import json",
            "import os",
            "import traceback",
            "try:",
            "    import world",
            "    import application",
            "    import engine_notify_handler",
            "    _cfg = NL_CONFIG",
            "    _level_id = str(_cfg['world_id'])",
            "    _level_name = _cfg['world_name'].encode('utf-8')",
            "    # 世界目录由引擎决定（实测在外部私有目录），内部与外部都检查",
            "    _exists = any(os.path.isfile(os.path.join(r, 'minecraftWorlds', _level_id, 'level.dat')) for r in DATA_ROOTS)",
            "    if not _exists and world.create_world(_level_id, 2, False, False, '20261216'):",
            "        world.set_world_info(_level_id, {",
            "            'basic_info': {'game_type': 1, 'difficulty': 0, 'level_name': _level_name, 'player_permission_level': 1},",
            "            'option_info': {}, 'cheat_info': {'enable': True}})",
            "    application.instance.InitOfflinePlayer(0, 'NetherLink')",
            "    engine_notify_handler.instance.set_offline_start('1')",
            "    # 启用的包：NL_CONFIG 里固定的 + PC 同步来的（按包名在 games/com.netease 的行为包/资源包目录里找）",
            "    _packs = {}",
            "    if os.path.isfile(SYNC_STATE):",
            "        with open(SYNC_STATE, 'rb') as _f:",
            "            _packs = json.load(_f)",
            "    _bps = [str(p) for p in _cfg['behavior_packs']] + [p.encode('utf-8') for p in _packs.get('behavior_packs', [])]",
            "    _rps = [str(p) for p in _cfg['resource_packs']] + [p.encode('utf-8') for p in _packs.get('resource_packs', [])]",
            "    _played = world.play_world(_level_id, _level_name, _rps, _bps,",
            "        {'user_name': 'NetherLink', 'user_id': '0'}, None, {'multiplayer_game_type': 0}, None)",
            "    if not _played:",
            "        raise RuntimeError('world.play_world returned %r (existing=%r)' % (_played, _exists))",
            "except BaseException:",
            "    with open(os.path.join(SESSION_DIR, 'start_world.error.txt'), 'w') as _f:",
            "        _f.write(traceback.format_exc())",
            "    raise",
            "");
}
