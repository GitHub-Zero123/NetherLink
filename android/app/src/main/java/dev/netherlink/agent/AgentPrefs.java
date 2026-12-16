package dev.netherlink.agent;

import android.content.Context;

import java.io.File;

/**
 * 跨进程共享的小标记，存为私有目录下的文件（多进程下 SharedPreferences 有缓存问题）。
 */
public final class AgentPrefs {
    private static final String BOOT_SEEN = "agent/boot-seen";
    private static final String CONSOLE = "agent/console-enabled";

    private AgentPrefs() {}

    /** 记录收到过开机或更新广播：说明系统允许本应用自启动。 */
    static void markBootSeen(Context context) {
        AgentController.write(new File(context.getFilesDir(), BOOT_SEEN), String.valueOf(System.currentTimeMillis()));
    }

    public static boolean bootSeen(Context context) {
        return new File(context.getFilesDir(), BOOT_SEEN).isFile();
    }

    /** 悬浮控制台（用户调试路线，design.md §16）是否开启；agent 重启后保持。 */
    static boolean consoleEnabled(Context context) {
        return new File(context.getFilesDir(), CONSOLE).isFile();
    }

    static void setConsoleEnabled(Context context, boolean enabled) {
        File file = new File(context.getFilesDir(), CONSOLE);
        if (enabled) {
            AgentController.write(file, String.valueOf(System.currentTimeMillis()));
        } else if (file.isFile() && !file.delete()) {
            android.util.Log.w("NetherLink", "cannot clear console flag");
        }
    }
}
