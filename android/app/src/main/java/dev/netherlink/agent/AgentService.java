package dev.netherlink.agent;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.SecureRandom;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * :agent 进程中的前台服务：持有 libnetherlink_agent（游戏内运行时接入点；M1 起还有 PC 链路），并负责启动游戏。
 *
 * 不导出（exported=false）：只接受本应用（以及开发机上 root 身份的 am）发来的意图。
 * - ACTION_START：确保 agent 已启动；
 * - ACTION_LAUNCH_GAME：为运行时开新会话并启动游戏；
 * - ACTION_REQUEST：把一个请求转发给游戏内运行时，结果写入 files/agent/requests/<request_id>.json 并输出到 logcat
 *   （开发用的本机入口，与 PC 链路走同一个原生接口）；
 * - ACTION_CONNECT_PC：连接 PC（extras: endpoint = nl+tcp://host:port，token），设置保存到私有目录，
 *   服务重启后自动重连；ACTION_DISCONNECT_PC 断开并清除设置。
 *   配对（M1 第 4 步）落地后由配对流程写入同样的设置。
 */
public final class AgentService extends Service {
    public static final String ACTION_START = "dev.netherlink.agent.START";
    public static final String ACTION_LAUNCH_GAME = "dev.netherlink.agent.LAUNCH_GAME";
    public static final String ACTION_REQUEST = "dev.netherlink.agent.REQUEST";
    public static final String ACTION_CONNECT_PC = "dev.netherlink.agent.CONNECT_PC";
    public static final String ACTION_DISCONNECT_PC = "dev.netherlink.agent.DISCONNECT_PC";

    public static final String EXTRA_WORLD_ID = "world";
    public static final String EXTRA_WORLD_NAME = "world_name";
    public static final String EXTRA_ENGINE_PARAMS = "params";
    public static final String EXTRA_DEBUG_SCRIPT = "script";
    public static final String EXTRA_METHOD = "method";
    public static final String EXTRA_PARAMS_JSON = "params_json";
    public static final String EXTRA_TIMEOUT_MS = "timeout_ms";
    public static final String EXTRA_REQUEST_ID = "request_id";
    public static final String EXTRA_ENDPOINT = "endpoint";
    public static final String EXTRA_TOKEN = "token";

    private static final String LINK_SETTINGS = "pc-link.json";
    private static final String DEVICE_ID = "device-id.txt";

    private static final String TAG = "NetherLink";
    private static final String CHANNEL_ID = "agent";
    private static final int NOTIFICATION_ID = 1;

    // 运行时请求会阻塞到有结果为止，放到独立线程池；不阻塞服务主线程
    private final ExecutorService requests = Executors.newCachedThreadPool();
    private int runtimePort;

    public static void start(Context context, Intent intent) {
        intent.setClass(context, AgentService.class);
        context.startForegroundService(intent);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        startForeground(NOTIFICATION_ID, buildNotification("正在启动"));
        runtimePort = NativeAgent.start();
        Log.i(TAG, "agent service started, runtime port " + runtimePort);
        updateNotification(runtimePort > 0 ? "运行中 · 运行时端口 " + runtimePort : "运行时接入点启动失败");
        if (runtimePort > 0) {
            JSONObject saved = readJson(new File(getFilesDir(), LINK_SETTINGS));
            if (saved != null) {
                connectPc(saved.optString(EXTRA_ENDPOINT), saved.optString(EXTRA_TOKEN), false);
            }
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? ACTION_START : intent.getAction();
        if (ACTION_LAUNCH_GAME.equals(action)) {
            JSONObject result = GameLauncher.launch(this, GameLauncher.Request.fromIntent(intent));
            Log.i(TAG, "agent_launch " + result);
        } else if (ACTION_REQUEST.equals(action)) {
            forwardRequest(intent);
        } else if (ACTION_CONNECT_PC.equals(action)) {
            connectPc(intent.getStringExtra(EXTRA_ENDPOINT), intent.getStringExtra(EXTRA_TOKEN), true);
        } else if (ACTION_DISCONNECT_PC.equals(action)) {
            NativeAgent.disconnectPc();
            if (!new File(getFilesDir(), LINK_SETTINGS).delete()) {
                Log.i(TAG, "pc_link no saved settings");
            }
            Log.i(TAG, "pc_link disconnected");
            updateNotification("运行中 · 未连接 PC");
        }
        return START_STICKY;
    }

    private void connectPc(String endpoint, String token, boolean save) {
        if (endpoint == null || endpoint.isEmpty() || token == null || token.isEmpty()) {
            Log.w(TAG, "pc_link rejected: endpoint and token are required");
            return;
        }
        String deviceName = Build.MANUFACTURER + " " + Build.MODEL;
        String result = NativeAgent.connectPc(endpoint, token, deviceId(), deviceName);
        Log.i(TAG, "pc_link " + result);
        try {
            if (!new JSONObject(result).optBoolean("ok")) {
                return;
            }
        } catch (JSONException e) {
            return;
        }
        if (save) {
            try {
                JSONObject settings = new JSONObject().put(EXTRA_ENDPOINT, endpoint).put(EXTRA_TOKEN, token);
                write(new File(getFilesDir(), LINK_SETTINGS), settings.toString());
            } catch (JSONException e) {
                Log.w(TAG, "cannot save pc link settings", e);
            }
        }
        updateNotification("运行中 · PC " + endpoint);
    }

    /** 设备 ID：首次使用时随机生成并保存在私有目录，卸载重装后会变。不使用任何硬件标识。 */
    private String deviceId() {
        File file = new File(getFilesDir(), DEVICE_ID);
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

    private static String readText(File file) {
        if (!file.isFile()) {
            return null;
        }
        try {
            return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8).trim();
        } catch (IOException e) {
            return null;
        }
    }

    private static JSONObject readJson(File file) {
        String text = readText(file);
        if (text == null) {
            return null;
        }
        try {
            return new JSONObject(text);
        } catch (JSONException e) {
            Log.w(TAG, "ignoring malformed " + file);
            return null;
        }
    }

    private void forwardRequest(Intent intent) {
        String method = intent.getStringExtra(EXTRA_METHOD);
        String params = intent.getStringExtra(EXTRA_PARAMS_JSON);
        String requestId = intent.getStringExtra(EXTRA_REQUEST_ID);
        int timeoutMs = intent.getIntExtra(EXTRA_TIMEOUT_MS, 30_000);
        if (method == null || requestId == null || !requestId.matches("[A-Za-z0-9_-]{1,64}")) {
            Log.w(TAG, "agent_request rejected: method and a safe request_id are required");
            return;
        }
        File out = new File(getExternalFilesDir("agent"), "requests/" + requestId + ".json");
        requests.execute(() -> {
            String result = NativeAgent.request(method, params != null ? params : "{}", timeoutMs);
            Log.i(TAG, "agent_request " + requestId + " " + result);
            write(out, result);
        });
    }

    private static void write(File file, String text) {
        File parent = file.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            Log.w(TAG, "cannot create " + parent);
            return;
        }
        File temporary = new File(file.getPath() + ".tmp");
        try (FileOutputStream stream = new FileOutputStream(temporary)) {
            stream.write(text.getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "cannot write " + file, e);
            return;
        }
        if (!temporary.renameTo(file)) {
            Log.w(TAG, "cannot rename " + temporary);
        }
    }

    private Notification buildNotification(String text) {
        NotificationManager manager = getSystemService(NotificationManager.class);
        if (manager.getNotificationChannel(CHANNEL_ID) == null) {
            manager.createNotificationChannel(
                    new NotificationChannel(CHANNEL_ID, "NetherLink agent", NotificationManager.IMPORTANCE_LOW));
        }
        return new Notification.Builder(this, CHANNEL_ID)
                .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
                .setContentTitle("NetherLink")
                .setContentText(text)
                .setOngoing(true)
                .build();
    }

    private void updateNotification(String text) {
        getSystemService(NotificationManager.class).notify(NOTIFICATION_ID, buildNotification(text));
    }

    @Override
    public void onDestroy() {
        requests.shutdownNow();
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
