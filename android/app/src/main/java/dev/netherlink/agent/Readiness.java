package dev.netherlink.agent;

import android.app.KeyguardManager;
import android.app.NotificationManager;
import android.content.Context;
import android.os.PowerManager;
import android.provider.Settings;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * 就绪条件（design.md §7）：AI 能随时拉起游戏、关联能长期在线的前提。
 * 在 :agent 进程中计算并放进状态快照；主界面展示并提供修复入口，PC 侧的 nlk doctor / status 读取同一份结果。
 *
 * 每项：{id, state: ok | missing | unknown, required}。required=false 的项只是建议。
 */
public final class Readiness {
    public static final String RUNTIME = "runtime_confirmed";
    public static final String OVERLAY = "background_launch";
    public static final String BATTERY = "battery_unrestricted";
    public static final String NOTIFICATIONS = "notifications";
    public static final String AUTOSTART = "autostart";
    public static final String SCREEN_LOCK = "no_screen_lock";

    private Readiness() {}

    static JSONArray evaluate(Context context, boolean runtimeConfirmed) throws JSONException {
        PowerManager power = context.getSystemService(PowerManager.class);
        NotificationManager notifications = context.getSystemService(NotificationManager.class);
        KeyguardManager keyguard = context.getSystemService(KeyguardManager.class);
        JSONArray items = new JSONArray();
        items.put(item(RUNTIME, runtimeConfirmed ? "ok" : "missing", true));
        items.put(item(OVERLAY, Settings.canDrawOverlays(context) ? "ok" : "missing", true));
        items.put(item(BATTERY, power.isIgnoringBatteryOptimizations(context.getPackageName()) ? "ok" : "missing", true));
        items.put(item(NOTIFICATIONS, notifications.areNotificationsEnabled() ? "ok" : "missing", false));
        // 厂商的自启动开关大多无法查询：收到过开机或更新广播才能确认
        items.put(item(AUTOSTART, AgentPrefs.bootSeen(context) ? "ok" : "unknown", false));
        items.put(item(SCREEN_LOCK, keyguard.isDeviceSecure() ? "missing" : "ok", false));
        return items;
    }

    private static JSONObject item(String id, String state, boolean required) throws JSONException {
        return new JSONObject().put("id", id).put("state", state).put("required", required);
    }
}
