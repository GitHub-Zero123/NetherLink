package dev.netherlink.agent;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.net.ConnectivityManager;
import android.net.Network;
import android.os.Binder;
import android.os.IBinder;
import android.os.Process;
import android.util.Log;

import org.json.JSONObject;

import java.io.File;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

import dev.netherlink.app.LauncherActivity;

/**
 * :agent 进程中的前台服务：持有 libnetherlink_agent（游戏内运行时接入点与 PC 链路），负责游戏的启动与停止。
 *
 * - 本应用的其他进程经 IAgentService（AIDL）绑定它：主界面读取状态与操作，:game 登记会话（见 AgentController）；
 * - 常驻通知显示 PC 链路与游戏状态，游戏运行时带"停止游戏"按钮；
 * - START_STICKY：被系统回收后自动重启；开机与更新后重连仅在用户主动开启时生效。
 *
 * 不导出（exported=false）。下列意图只供本应用与开发机上 root 身份的 am 使用（开发自动化）：
 * ACTION_START、ACTION_LAUNCH_GAME、ACTION_STOP_GAME、ACTION_REQUEST、ACTION_CONNECT_PC、ACTION_DISCONNECT_PC。
 */
public final class AgentService extends Service {
    public static final String ACTION_START = "dev.netherlink.agent.START";
    public static final String ACTION_LAUNCH_GAME = "dev.netherlink.agent.LAUNCH_GAME";
    public static final String ACTION_STOP_GAME = "dev.netherlink.agent.STOP_GAME";
    public static final String ACTION_REQUEST = "dev.netherlink.agent.REQUEST";
    public static final String ACTION_CONNECT_PC = "dev.netherlink.agent.CONNECT_PC";
    public static final String ACTION_DISCONNECT_PC = "dev.netherlink.agent.DISCONNECT_PC";
    /** 通知栏"关闭控制台"。 */
    public static final String ACTION_CONSOLE_OFF = "dev.netherlink.agent.CONSOLE_OFF";
    /** 开发用：把完整状态写到 Android/data/<包名>/files/agent/state.json。 */
    public static final String ACTION_DUMP_STATE = "dev.netherlink.agent.DUMP_STATE";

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

    private static final String TAG = "NetherLink";
    private static final String CHANNEL_ID = "agent";
    private static final int NOTIFICATION_ID = 1;

    private final ExecutorService requests = Executors.newCachedThreadPool();
    private AgentController controller;
    private ConnectivityManager.NetworkCallback networkCallback;
    private String notificationKey;
    private dev.netherlink.agent.console.ConsoleOverlay console;

    public static void start(Context context, Intent intent) {
        intent.setClass(context, AgentService.class);
        context.startForegroundService(intent);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        startForeground(NOTIFICATION_ID, buildNotification("正在启动", null, false));
        int port;
        try {
            controller = AgentController.get(this);
            console = new dev.netherlink.agent.console.ConsoleOverlay(this, () -> controller.setConsole(false));
            port = controller.start(new AgentController.ChangeListener() {
                @Override
                public void onStateChanged(JSONObject state) {
                    updateNotification(state);
                }

                @Override
                public void onConsoleChanged(boolean enabled) {
                    console.setEnabled(enabled);
                }
            });
        } catch (Throwable error) {
            // 记下原因给界面显示（例如原生库加载失败），然后照常崩溃，由系统重启
            AgentStartup.record(this, "后台服务启动时出错", error);
            throw error;
        }
        if (port <= 0) {
            AgentStartup.record(this, "原生运行时没有启动（本机端口不可用）", null);
        } else {
            AgentStartup.clear(this);
        }
        if (port > 0) {
            networkCallback = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    NativeAgent.retryPcIfWaiting();
                }
            };
            try {
                getSystemService(ConnectivityManager.class).registerDefaultNetworkCallback(networkCallback);
            } catch (RuntimeException e) {
                networkCallback = null;
                Log.w(TAG, "network callback unavailable, using timed retries", e);
            }
        }
        Log.i(TAG, "agent service started, runtime port " + port);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? ACTION_START : intent.getAction();
        if (ACTION_LAUNCH_GAME.equals(action)) {
            Log.i(TAG, "agent_launch " + controller.launch(GameLauncher.Request.fromIntent(intent)));
        } else if (ACTION_STOP_GAME.equals(action)) {
            Log.i(TAG, "agent_stop " + controller.stop());
        } else if (ACTION_REQUEST.equals(action)) {
            forwardRequest(intent);
        } else if (ACTION_CONNECT_PC.equals(action)) {
            controller.connectPc(intent.getStringExtra(EXTRA_ENDPOINT), intent.getStringExtra(EXTRA_TOKEN), AgentController.LinkMode.SAVE);
        } else if (ACTION_CONSOLE_OFF.equals(action)) {
            controller.setConsole(false);
        } else if (ACTION_DUMP_STATE.equals(action)) {
            AgentController.write(new File(getExternalFilesDir("agent"), "state.json"), controller.state().toString());
        } else if (ACTION_DISCONNECT_PC.equals(action)) {
            controller.disconnectPc();
            Log.i(TAG, "pc_link disconnected");
        }
        return START_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return binder;
    }

    // ---- IAgentService -------------------------------------------------------

    private final IAgentService.Stub binder = new IAgentService.Stub() {
        @Override
        public String getState() {
            return controller.state().toString();
        }

        @Override
        public void registerListener(IAgentListener listener) {
            if (listener != null) {
                controller.register(listener);
            }
        }

        @Override
        public void unregisterListener(IAgentListener listener) {
            if (listener != null) {
                controller.unregister(listener);
            }
        }

        @Override
        public String launchGame(String requestJson) {
            return controller.launch(GameLauncher.Request.fromJson(requestJson)).toString();
        }

        @Override
        public String stopGame() {
            return controller.stop().toString();
        }

        @Override
        public String confirmRuntime() {
            return controller.confirmRuntime().toString();
        }

        @Override
        public String connectPc(String endpoint, String token) {
            return controller.connectPc(endpoint, token, AgentController.LinkMode.SAVE).toString();
        }

        @Override
        public String pairPc(String endpoint, String code) {
            return controller.connectPc(endpoint, code, AgentController.LinkMode.PAIR).toString();
        }

        @Override
        public String savePresets(String data) {
            return controller.savePresets(data).toString();
        }

        @Override
        public String testRoute(String uri) {
            int ms = NativeAgent.testRoute(uri);
            return "{\"ms\":" + ms + "}";
        }

        @Override
        public void disconnectPc() {
            controller.disconnectPc();
        }

        @Override
        public String setConsole(boolean enabled) {
            return controller.setConsole(enabled).toString();
        }

        @Override
        public String attachGame(String sessionId, int pid, IGameClient client) {
            if (sessionId == null || client == null || Binder.getCallingUid() != Process.myUid()) {
                return AgentController.failure("invalid_argument", "需要会话 ID 与回调对象").toString();
            }
            return controller.attachGame(sessionId, pid, client).toString();
        }

        @Override
        public void reportGameEvent(String sessionId, String stage, String detailJson) {
            controller.onGameEvent(sessionId, stage, detailJson);
        }
    };

    // ---- 开发用的本机请求入口 ------------------------------------------------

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
            AgentController.write(out, result);
        });
    }

    // ---- 通知 ----------------------------------------------------------------

    private void updateNotification(JSONObject state) {
        JSONObject link = state.optJSONObject("link");
        JSONObject game = state.optJSONObject("game");
        String linkText = describeLink(link);
        String gameText = describeGame(game);
        boolean running = game != null && isLive(game.optString("phase"));
        JSONObject consoleState = state.optJSONObject("console");
        consoleOn = consoleState != null && consoleState.optBoolean("enabled");
        String key = linkText + "|" + gameText + "|" + running + "|" + consoleOn;
        if (key.equals(notificationKey)) {
            return;
        }
        notificationKey = key;
        getSystemService(NotificationManager.class)
                .notify(NOTIFICATION_ID, buildNotification(linkText, gameText, running));
    }

    static boolean isLive(String phase) {
        return AgentController.PHASE_LAUNCHING.equals(phase) || AgentController.PHASE_LOADING.equals(phase)
                || AgentController.PHASE_IN_WORLD.equals(phase) || AgentController.PHASE_REATTACHING.equals(phase);
    }

    static String describeLink(JSONObject link) {
        if (link == null) {
            return "未连接电脑";
        }
        JSONObject pc = link.optJSONObject("pc");
        String pcName = pc != null ? pc.optString("name", "电脑") : "电脑";
        switch (link.optString("state")) {
            case "online": return "已连接 " + pcName;
            case "connecting":
            case "handshaking": return "正在连接电脑";
            case "backoff": return "电脑离线，正在重试";
            case "timed_out": return "配对超时，请重新配对";
            case "rejected": return "电脑拒绝连接，需要重新配对";
            default: return link.optBoolean("configured") ? "正在连接电脑" : "未连接电脑";
        }
    }

    static String describeGame(JSONObject game) {
        if (game == null) {
            return null;
        }
        switch (game.optString("phase")) {
            case AgentController.PHASE_LAUNCHING: return "游戏启动中";
            case AgentController.PHASE_REATTACHING: return "正在恢复游戏连接";
            case AgentController.PHASE_LOADING: return "游戏加载中";
            case AgentController.PHASE_IN_WORLD: return "游戏运行中 · " + game.optString("world_name", "");
            default: return null;
        }
    }

    private boolean consoleOn;

    private Notification buildNotification(String title, String text, boolean gameRunning) {
        NotificationManager manager = getSystemService(NotificationManager.class);
        if (manager.getNotificationChannel(CHANNEL_ID) == null) {
            NotificationChannel channel = new NotificationChannel(CHANNEL_ID, "NetherLink 后台服务", NotificationManager.IMPORTANCE_LOW);
            channel.setDescription("保持与电脑的连接，并管理游戏进程");
            channel.setShowBadge(false);
            manager.createNotificationChannel(channel);
        }
        PendingIntent open = PendingIntent.getActivity(this, 0,
                new Intent(this, LauncherActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP),
                PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        Notification.Builder builder = new Notification.Builder(this, CHANNEL_ID)
                .setSmallIcon(dev.netherlink.R.drawable.ic_stat_netherlink)
                .setContentTitle(title)
                .setContentText(text != null ? text : "游戏未运行")
                .setContentIntent(open)
                .setOngoing(true)
                .setShowWhen(false)
                .setCategory(Notification.CATEGORY_SERVICE);
        if (gameRunning) {
            PendingIntent stop = PendingIntent.getService(this, 1,
                    new Intent(this, AgentService.class).setAction(ACTION_STOP_GAME),
                    PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
            builder.addAction(new Notification.Action.Builder(null, "停止游戏", stop).build());
        }
        if (consoleOn) {
            PendingIntent off = PendingIntent.getService(this, 2,
                    new Intent(this, AgentService.class).setAction(ACTION_CONSOLE_OFF),
                    PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
            builder.addAction(new Notification.Action.Builder(null, "关闭控制台", off).build());
        }
        return builder.build();
    }

    @Override
    public void onConfigurationChanged(android.content.res.Configuration config) {
        super.onConfigurationChanged(config);
        if (console != null) {
            console.onConfigurationChanged(); // 横竖屏切换：悬浮窗重新布局
        }
    }

    @Override
    public void onDestroy() {
        if (networkCallback != null) {
            getSystemService(ConnectivityManager.class).unregisterNetworkCallback(networkCallback);
        }
        requests.shutdownNow();
        if (console != null) {
            console.destroy();
        }
        super.onDestroy();
    }
}
