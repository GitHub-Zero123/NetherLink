package dev.netherlink.agent;

import android.app.ActivityManager;
import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.os.Process;
import android.os.SystemClock;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.List;
import java.util.Locale;

import dev.netherlink.game.GameContract;
import dev.netherlink.runtime.DevRuntime;

/**
 * 启动游戏：解析已安装的 dev 版、检查用户确认、为游戏内运行时开新会话（端口 + 令牌），然后启动 :game。
 * 在 :agent 进程中由 AgentService 调用。每次都在全新的游戏进程里启动：同一进程内引擎库不能被第二个类加载器加载。
 */
public final class GameLauncher {
    private static final String GAME_PROCESS_SUFFIX = ":game";
    private static final long GAME_EXIT_TIMEOUT_MS = 5_000;
    private static final long GAME_EXIT_POLL_MS = 50;

    /** 启动请求。字段都可为空，空值使用默认。 */
    public static final class Request {
        public String worldId;
        public String worldName;
        public String engineParams;
        public String debugScript;

        /** {"world":..,"world_name":..,"params":..}；无法解析时返回默认请求。 */
        public static Request fromJson(String text) {
            Request request = new Request();
            if (text == null || text.isEmpty()) {
                return request;
            }
            try {
                JSONObject json = new JSONObject(text);
                request.worldId = json.optString("world", null);
                request.worldName = json.optString("world_name", null);
                request.engineParams = json.optString("params", null);
            } catch (JSONException ignored) {
                // 使用默认
            }
            return request;
        }

        public static Request fromIntent(Intent intent) {
            Request request = new Request();
            if (intent != null) {
                request.worldId = intent.getStringExtra(AgentService.EXTRA_WORLD_ID);
                request.worldName = intent.getStringExtra(AgentService.EXTRA_WORLD_NAME);
                request.engineParams = intent.getStringExtra(AgentService.EXTRA_ENGINE_PARAMS);
                request.debugScript = intent.getStringExtra(AgentService.EXTRA_DEBUG_SCRIPT);
            }
            return request;
        }
    }

    private GameLauncher() {}

    /** 返回 {"ok":true,"session":...,"session_dir":...} 或 {"ok":false,"error":{code,message}}。 */
    public static JSONObject launch(Context context, Request request) {
        try {
            DevRuntime.Info runtime;
            try {
                runtime = DevRuntime.detect(context);
            } catch (DevRuntime.NotInstalledException e) {
                return failure("runtime_not_installed", e.getMessage());
            }
            if (!runtime.engineLibraryPresent) {
                return failure("runtime_engine_missing", "dev 版 " + runtime.versionName + " 缺少引擎库 libminecraftpe.so（需要 arm64 版本）");
            }
            if (!runtime.engineLibraryPresent) {
                return failure("runtime_not_installed", "未找到 libminecraftpe.so：" + runtime.nativeLibraryDir);
            }
            if (!DevRuntime.isConfirmed(context, runtime)) {
                return failure("needs_user_action", "需要先在 NetherLink 中确认使用这个 dev 版（版本或签名已变化时也需要重新确认）");
            }
            NativeAgent.setDataDirs(context);
            int port = NativeAgent.start();
            if (port <= 0) {
                return failure("internal_error", "agent 运行时接入点未能启动");
            }

            // 先等旧的游戏进程真正退出再启动：killProcess 是异步的，旧进程还在时它的 MainActivity（singleTop）仍在栈顶，
            // 新的启动会交给它（START_DELIVERED_TO_TOP），随后旧进程退出，新的 :game 进程不会启动
            if (!killGameProcessAndWait(context, GAME_EXIT_TIMEOUT_MS)) {
                return failure("timeout", "旧的游戏进程在 " + GAME_EXIT_TIMEOUT_MS / 1000 + " 秒内没有退出，没有启动新的游戏；请稍后重试");
            }

            String sessionId = "s-" + new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
            File sessionDir = new File(context.getExternalFilesDir("sessions"), sessionId);
            if (!sessionDir.mkdirs()) {
                return failure("internal_error", "无法创建会话目录 " + sessionDir);
            }
            String token = NativeAgent.openRuntimeSession();

            Bundle env = new Bundle();
            env.putString("NL_SESSION_ID", sessionId);

            String worldId = request.worldId != null ? request.worldId : GameContract.DEFAULT_WORLD_ID;
            // 存档的显示名以 agent 的存档配置为准（进世界脚本读取）；这里只用于会话记录
            String worldName = request.worldName != null ? request.worldName
                    : worldId.equals(GameContract.DEFAULT_WORLD_ID) ? GameContract.DEFAULT_WORLD_NAME : worldId;
            Intent intent = new Intent()
                    .setClassName(context, GameContract.DECLARED_ACTIVITY)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    .putExtra(GameContract.EXTRA_SESSION_ID, sessionId)
                    .putExtra(GameContract.EXTRA_SESSION_DIR, sessionDir.getAbsolutePath())
                    .putExtra(GameContract.EXTRA_RUNTIME_APK, runtime.sourceDir)
                    .putExtra(GameContract.EXTRA_RUNTIME_SPLITS, runtime.splitSourceDirs)
                    .putExtra(GameContract.EXTRA_RUNTIME_LIB_DIR, runtime.nativeLibraryDir)
                    .putExtra(GameContract.EXTRA_RUNTIME_VERSION_CODE, runtime.versionCode)
                    .putExtra(GameContract.EXTRA_RUNTIME_THEME, runtime.gameActivityTheme)
                    .putExtra(GameContract.EXTRA_WORLD_ID, worldId)
                    .putExtra(GameContract.EXTRA_WORLD_NAME, worldName)
                    .putExtra(GameContract.EXTRA_RUNTIME_PORT, port)
                    .putExtra(GameContract.EXTRA_RUNTIME_TOKEN, token)
                    .putExtra(GameContract.EXTRA_ENV, env);
            if (request.debugScript != null) {
                intent.putExtra(GameContract.EXTRA_DEBUG_SCRIPT, request.debugScript);
            }
            if (request.engineParams != null && !request.engineParams.trim().isEmpty()) {
                intent.putExtra(GameContract.EXTRA_ENGINE_PARAMS, request.engineParams.trim());
            }
            context.startActivity(intent);
            return new JSONObject()
                    .put("ok", true)
                    .put("session", sessionId)
                    .put("session_dir", sessionDir.getAbsolutePath())
                    .put("world_id", worldId)
                    .put("world_name", worldName)
                    .put("runtime_port", port)
                    .put("runtime_token", token); // 只交给 AgentController，不对外返回
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        } catch (RuntimeException e) {
            return failure("internal_error", String.valueOf(e));
        }
    }

    /** 当前游戏进程的 pid，没有时返回 0。 */
    public static int findGamePid(Context context) {
        ActivityManager manager = context.getSystemService(ActivityManager.class);
        List<ActivityManager.RunningAppProcessInfo> processes = manager.getRunningAppProcesses();
        if (processes == null) {
            return 0;
        }
        String target = context.getPackageName() + GAME_PROCESS_SUFFIX;
        for (ActivityManager.RunningAppProcessInfo process : processes) {
            if (target.equals(process.processName)) {
                return process.pid;
            }
        }
        return 0;
    }

    public static void killGameProcess(Context context) {
        ActivityManager manager = context.getSystemService(ActivityManager.class);
        List<ActivityManager.RunningAppProcessInfo> processes = manager.getRunningAppProcesses();
        if (processes == null) {
            return;
        }
        String target = context.getPackageName() + GAME_PROCESS_SUFFIX;
        for (ActivityManager.RunningAppProcessInfo process : processes) {
            if (target.equals(process.processName)) {
                Process.killProcess(process.pid);
            }
        }
    }

    /**
     * 结束游戏进程并等它退出（findGamePid 返回 0），每 50 ms 查一次，最多等 timeoutMs。
     * 没有游戏进程时立即返回 true；超时返回 false。在调用线程上同步等待，通常只需约 100 ms。
     */
    static boolean killGameProcessAndWait(Context context, long timeoutMs) {
        killGameProcess(context);
        long deadline = SystemClock.uptimeMillis() + timeoutMs;
        while (findGamePid(context) != 0) {
            if (SystemClock.uptimeMillis() >= deadline) {
                return false;
            }
            SystemClock.sleep(GAME_EXIT_POLL_MS);
        }
        return true;
    }

    private static JSONObject failure(String code, String message) {
        try {
            return new JSONObject().put("ok", false)
                    .put("error", new JSONObject().put("code", code).put("message", message));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }
}
