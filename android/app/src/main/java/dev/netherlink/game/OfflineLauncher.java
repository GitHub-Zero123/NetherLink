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
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * 离线进世界：跳过网易 SDK 初始化与登录后，在引擎就绪时经 Python 桥依次执行
 * 探测 → 隐藏启动器界面 → 创建/进入离线世界 → 确认已进入世界。
 *
 * 由 NlGameActivity.tick()（引擎每帧回调）驱动；同一时刻只有一个请求在途，
 * 每个请求与结果都写入启动证据。
 */
final class OfflineLauncher {
    private static final long RETRY_DELAY_MS = 1_000;
    private static final int MAX_RESULT_CHARS = 2_000;

    private static final class Step {
        final String name;
        final String message;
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
    private long nextAttemptAt;
    private String lastScreen;

    private OfflineLauncher(String enginePath) {
        this.enginePath = enginePath;
    }

    static OfflineLauncher create(String enginePath, File dataRoot, File sessionDir, String worldId, String worldName)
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
        JSONObject globals = new JSONObject()
                .put("DATA_ROOT", dataRoot.getAbsolutePath())
                .put("NL_CONFIG", config);

        launcher.steps.add(new Step("probe", eval("True"), 60, false, true));
        launcher.steps.add(new Step("hide_launcher", eval(HIDE_LAUNCHER_EXPRESSION), 3, true, false));
        // play_world 不可重复提交：只尝试一次
        launcher.steps.add(new Step("start_world", rpc("__builtin__", "execfile",
                new JSONArray().put(script.getAbsolutePath()).put(globals)), 1, false, false));
        launcher.steps.add(new Step("confirm_in_world", eval(IN_WORLD_EXPRESSION), 300, false, true));
        return launcher;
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
        attempts++;
        if (attempts == 1 || attempts % 10 == 0) {
            Bootstrap.record("py_request", Bootstrap.detail("step", step.name, "attempt", attempts));
        }
        try {
            EngineBridge.call(activity, step.message, new Callback((code, result) -> onResult(step, code, result)));
        } catch (Throwable error) {
            inFlight = false;
            finished = true;
            Bootstrap.record("py_request_failed", Bootstrap.detail("step", step.name, "error", Bootstrap.error(error)));
        }
    }

    private synchronized void onResult(Step step, int code, String result) {
        inFlight = false;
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
            if (index >= steps.size()) {
                finished = true;
                Bootstrap.record("offline_world_entered");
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

    /** 隐藏启动器场景（失败不影响后续步骤）。 */
    private static final String HIDE_LAUNCHER_EXPRESSION =
            "(lambda scene: (scene.setVisible(False), True)[1] if scene is not None and scene.getName() == 'launcher_scene' else False)"
            + "(getattr(__import__('sys').modules.get('launcher.launcher'), 'base_scene', None))";

    private static final String IN_WORLD_EXPRESSION =
            "__import__('clientlevel').get_level_id() not in (None, -1, '-1')";

    /** 游戏内 Python 2：不存在时创建创造模式、允许作弊的离线世界，然后以离线玩家进入。 */
    private static final String START_WORLD_SCRIPT = String.join("\n",
            "# coding: utf-8",
            "# Generated by NetherLink. Runs inside the game's Python 2 via nativeJsCall execfile.",
            "import os",
            "import world",
            "import application",
            "import engine_notify_handler",
            "_cfg = NL_CONFIG",
            "_level_id = str(_cfg['world_id'])",
            "_level_name = _cfg['world_name'].encode('utf-8')",
            "if not os.path.isfile(os.path.join(DATA_ROOT, 'minecraftWorlds', _level_id, 'level.dat')):",
            "    assert world.create_world(_level_id, 2, False, False, '20261216')",
            "    assert world.set_world_info(_level_id, {",
            "        'basic_info': {'game_type': 1, 'difficulty': 0, 'level_name': _level_name, 'player_permission_level': 1},",
            "        'option_info': {}, 'cheat_info': {'enable': True}})",
            "application.instance.InitOfflinePlayer(0, 'NetherLink')",
            "engine_notify_handler.instance.set_offline_start('1')",
            "assert world.play_world(_level_id, _level_name, list(_cfg['resource_packs']), list(_cfg['behavior_packs']),",
            "    {'user_name': 'NetherLink', 'user_id': '0'}, None, {'multiplayer_game_type': 0}, None)",
            "");
}
