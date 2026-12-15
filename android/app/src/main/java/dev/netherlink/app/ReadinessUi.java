package dev.netherlink.app;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.ComponentName;
import android.content.Intent;
import android.net.Uri;
import android.provider.Settings;

import dev.netherlink.R;
import dev.netherlink.agent.Readiness;

/** 就绪条件在界面上的呈现：图标、文案与修复入口（跳转到对应的系统设置页）。 */
final class ReadinessUi {
    final int icon;
    final String title;
    final String okText;
    final String missingText;
    final String unknownText;

    private ReadinessUi(int icon, String title, String okText, String missingText, String unknownText) {
        this.icon = icon;
        this.title = title;
        this.okText = okText;
        this.missingText = missingText;
        this.unknownText = unknownText;
    }

    static ReadinessUi of(String id) {
        switch (id) {
            case Readiness.RUNTIME:
                return new ReadinessUi(R.drawable.ic_cube, "游戏运行时", "已确认使用手机上的 dev 版", "需要确认使用手机上的 dev 版", null);
            case Readiness.OVERLAY:
                return new ReadinessUi(R.drawable.ic_layers, "后台启动游戏", "AI 可以随时启动游戏",
                        "授予“显示在其他应用上层”，AI 才能在后台启动游戏", null);
            case Readiness.BATTERY:
                return new ReadinessUi(R.drawable.ic_battery, "不受电池优化限制", "后台服务不会被省电策略清理",
                        "允许后台运行，避免与电脑的连接被系统切断", null);
            case Readiness.NOTIFICATIONS:
                return new ReadinessUi(R.drawable.ic_bell, "通知", "在通知栏显示连接与游戏状态", "用于显示后台服务状态和“停止游戏”按钮", null);
            case Readiness.AUTOSTART:
                return new ReadinessUi(R.drawable.ic_power, "开机自启", "手机重启后会自动恢复连接", null,
                        "部分系统需要在设置中允许自启动，手机重启后才能自动恢复连接");
            case Readiness.SCREEN_LOCK:
                return new ReadinessUi(R.drawable.ic_lock, "无锁屏", "游戏可以随时显示", "测试机建议关闭锁屏：游戏只有在屏幕上可见时才会运行", null);
            default:
                return new ReadinessUi(R.drawable.ic_help, id, "", "", "");
        }
    }

    String describe(String state) {
        switch (state) {
            case "ok": return okText;
            case "unknown": return unknownText != null ? unknownText : missingText;
            default: return missingText != null ? missingText : unknownText;
        }
    }

    /** 打开能修复这一项的系统页面；返回是否有可用的入口。runtime 由调用方处理（进入确认流程）。 */
    static boolean fix(Activity activity, String id) {
        Uri packageUri = Uri.parse("package:" + activity.getPackageName());
        switch (id) {
            case Readiness.OVERLAY:
                return start(activity, new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION, packageUri));
            case Readiness.BATTERY:
                return start(activity, new Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS, packageUri))
                        || start(activity, new Intent(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS));
            case Readiness.NOTIFICATIONS:
                return start(activity, new Intent(Settings.ACTION_APP_NOTIFICATION_SETTINGS)
                        .putExtra(Settings.EXTRA_APP_PACKAGE, activity.getPackageName()));
            case Readiness.AUTOSTART:
                // 各厂商的自启动管理页；都不可用时打开应用详情
                for (ComponentName component : AUTOSTART_PAGES) {
                    if (start(activity, new Intent().setComponent(component))) {
                        return true;
                    }
                }
                return start(activity, new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, packageUri));
            case Readiness.SCREEN_LOCK:
                return start(activity, new Intent(Settings.ACTION_SECURITY_SETTINGS));
            default:
                return false;
        }
    }

    private static final ComponentName[] AUTOSTART_PAGES = {
            new ComponentName("com.miui.securitycenter", "com.miui.permcenter.autostart.AutoStartManagementActivity"),
            new ComponentName("com.hihonor.systemmanager", "com.hihonor.systemmanager.startupmgr.ui.StartupNormalAppListActivity"),
            new ComponentName("com.huawei.systemmanager", "com.huawei.systemmanager.startupmgr.ui.StartupNormalAppListActivity"),
            new ComponentName("com.coloros.safecenter", "com.coloros.safecenter.startupapp.StartupAppListActivity"),
            new ComponentName("com.oplus.safecenter", "com.oplus.safecenter.startupapp.StartupAppListActivity"),
            new ComponentName("com.vivo.permissionmanager", "com.vivo.permissionmanager.activity.BgStartUpManagerActivity"),
    };

    private static boolean start(Activity activity, Intent intent) {
        try {
            activity.startActivity(intent);
            return true;
        } catch (ActivityNotFoundException | SecurityException e) {
            return false;
        }
    }
}
