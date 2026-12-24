package dev.netherlink.app;

import org.json.JSONObject;

import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/** 界面文案中的时间与原因格式化。 */
final class Format {
    private Format() {}

    static String duration(long millis) {
        long seconds = Math.max(0, millis / 1000);
        long hours = seconds / 3600;
        long minutes = seconds % 3600 / 60;
        long rest = seconds % 60;
        return hours > 0 ? String.format(Locale.ROOT, "%d:%02d:%02d", hours, minutes, rest)
                : String.format(Locale.ROOT, "%d:%02d", minutes, rest);
    }

    static String ago(long at) {
        if (at <= 0) {
            return "";
        }
        long seconds = Math.max(0, (System.currentTimeMillis() - at) / 1000);
        if (seconds < 60) {
            return "刚刚";
        }
        if (seconds < 3600) {
            return seconds / 60 + " 分钟前";
        }
        if (seconds < 86400) {
            return seconds / 3600 + " 小时前";
        }
        return seconds / 86400 + " 天前";
    }

    static String clock(long at) {
        return new SimpleDateFormat("HH:mm:ss", Locale.ROOT).format(new Date(at));
    }

    static String exitReason(JSONObject exit) {
        String system = exit.optString("system_reason", "");
        switch (exit.optString("reason")) {
            case "stopped": return "已停止";
            case "replaced": return "被新的启动替换";
            case "lost": return "与后台服务失联";
            case "failed_to_start": return "启动失败";
            case "died":
                if (system.startsWith("crash")) {
                    return "崩溃退出";
                }
                if ("anr".equals(system)) {
                    return "无响应被结束";
                }
                if ("low_memory".equals(system)) {
                    return "因内存不足被结束";
                }
                return "进程退出";
            default: return "已结束";
        }
    }

    static String linkState(String state) {
        switch (state) {
            case "online": return "在线";
            case "connecting": return "正在连接";
            case "handshaking": return "正在握手";
            case "backoff": return "等待重试";
            case "timed_out": return "配对超时";
            case "upgrade_required": return "请升级电脑端";
            case "rejected": return "被电脑拒绝";
            case "stopped": return "已断开";
            default: return "未配置";
        }
    }

    static String linkTitle(String state) {
        switch (state) {
            case "upgrade_required": return "请升级电脑端";
            case "handshaking": return "正在与电脑握手";
            case "backoff": return "电脑暂时离线，等待重试";
            case "timed_out": return "配对超时";
            default: return "正在连接电脑";
        }
    }

    static String linkDetail(JSONObject link) {
        String state = link.optString("state");
        if ("upgrade_required".equals(state)) {
            return "电脑端 nlk 不支持新版身份验证。请升级并重启电脑端，手机会自动重连，无需重新配对。";
        }
        if ("timed_out".equals(state)) {
            return "15 秒内未能连接。请检查网络和电脑地址，运行 nlk pair 后重新配对。";
        }
        if ("backoff".equals(state)) {
            return "请检查网络和电脑上的 nlk 服务 · 已尝试 " + link.optInt("attempts") + " 次";
        }
        String address = "usb".equals(link.optString("route")) ? "USB 数据线"
                : link.optString("endpoint").replace("nl+tcp://", "");
        return address + " · 已尝试 " + link.optInt("attempts") + " 次";
    }

    static String phase(String phase) {
        switch (phase) {
            case "launching": return "启动中";
            case "loading": return "加载中";
            case "reattaching": return "恢复连接中";
            case "in_world": return "世界中";
            case "exited": return "已结束";
            default: return "未运行";
        }
    }

    static String stage(String stage) {
        switch (stage) {
            case "launch_requested": return "发出启动";
            case "launch_slow": return "启动较慢，仍在等待";
            case "game_attached": return "游戏连上后台服务";
            case "game_reattached": return "游戏重新连上后台服务";
            case "adopted": return "接管已在运行的游戏";
            case "agent_restarted": return "后台服务重启";
            case "agent_attached": return "游戏登记会话";
            case "agent_reattached": return "游戏重新登记会话";
            case "agent_disconnected": return "游戏与后台服务断开";
            case "agent_lost": return "后台服务未恢复，游戏退出";
            case "engine_ready": return "引擎就绪";
            case "runtime_installed": return "游戏内运行时已安装";
            case "runtime_retargeted": return "运行时改连新的接入点";
            case "unisdk_init_skipped": return "跳过网易 SDK";
            case "offline_world_entered": return "进入世界";
            case "offline_launch_failed": return "进入世界失败";
            case "stop_requested": return "请求停止";
            case "exited": return "游戏结束";
            case "on_create_enter": return "创建界面";
            case "on_resume": return "回到前台";
            case "on_pause": return "离开前台";
            default: return stage;
        }
    }
}
