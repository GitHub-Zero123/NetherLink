package dev.netherlink.agent;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
import android.util.Log;

import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * :agent 进程中的前台服务：持有 libnetherlink_agent（游戏内运行时接入点；M1 起还有 PC 链路），并负责启动游戏。
 *
 * 不导出（exported=false）：只接受本应用（以及开发机上 root 身份的 am）发来的意图。
 * - ACTION_START：确保 agent 已启动；
 * - ACTION_LAUNCH_GAME：为运行时开新会话并启动游戏；
 * - ACTION_REQUEST：把一个请求转发给游戏内运行时，结果写入 files/agent/requests/<request_id>.json 并输出到 logcat。
 *   这是 PC 链路就绪之前的本机入口，PC 链路接入后走同一个原生接口。
 */
public final class AgentService extends Service {
    public static final String ACTION_START = "dev.netherlink.agent.START";
    public static final String ACTION_LAUNCH_GAME = "dev.netherlink.agent.LAUNCH_GAME";
    public static final String ACTION_REQUEST = "dev.netherlink.agent.REQUEST";

    public static final String EXTRA_WORLD_ID = "world";
    public static final String EXTRA_WORLD_NAME = "world_name";
    public static final String EXTRA_ENGINE_PARAMS = "params";
    public static final String EXTRA_DEBUG_SCRIPT = "script";
    public static final String EXTRA_METHOD = "method";
    public static final String EXTRA_PARAMS_JSON = "params_json";
    public static final String EXTRA_TIMEOUT_MS = "timeout_ms";
    public static final String EXTRA_REQUEST_ID = "request_id";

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
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? ACTION_START : intent.getAction();
        if (ACTION_LAUNCH_GAME.equals(action)) {
            JSONObject result = GameLauncher.launch(this, GameLauncher.Request.fromIntent(intent));
            Log.i(TAG, "agent_launch " + result);
        } else if (ACTION_REQUEST.equals(action)) {
            forwardRequest(intent);
        }
        return START_STICKY;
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
