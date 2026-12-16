package dev.netherlink.agent;

import android.content.Context;
import android.os.Build;
import android.system.Os;
import android.system.OsConstants;

import java.io.File;
import java.io.PrintWriter;
import java.io.StringWriter;

/**
 * 后台服务（:agent）启动失败的记录，给界面进程显示原因用。
 * 典型原因：原生库加载失败（例如 16 KB 内存页的设备上加载 4 KB 对齐的库）、启动过程中的异常。
 * 同一应用的两个进程共用私有目录，所以用文件传递；启动成功时清除。
 */
public final class AgentStartup {
    private static final String FILE = "agent-startup-error.txt";

    private AgentStartup() {}

    static void record(Context context, String stage, Throwable error) {
        StringWriter trace = new StringWriter();
        if (error != null) {
            error.printStackTrace(new PrintWriter(trace));
        }
        AgentController.write(new File(context.getFilesDir(), FILE),
                stage + (error != null ? "：" + error + "\n" + trace : "") + "\n" + deviceSummary());
    }

    static void clear(Context context) {
        //noinspection ResultOfMethodCallIgnored
        new File(context.getFilesDir(), FILE).delete();
    }

    /** 上次启动失败的原因，没有时为 null。 */
    public static String lastFailure(Context context) {
        return AgentController.readText(new File(context.getFilesDir(), FILE));
    }

    /** 反馈问题用的设备信息：型号、系统版本、ABI、内存页大小。 */
    public static String deviceSummary() {
        long page = 0;
        try {
            page = Os.sysconf(OsConstants._SC_PAGESIZE);
        } catch (RuntimeException ignored) {
            // 取不到时不显示
        }
        return Build.MANUFACTURER + " " + Build.MODEL + " · Android " + Build.VERSION.RELEASE + "（API " + Build.VERSION.SDK_INT + "）"
                + " · " + String.join("/", Build.SUPPORTED_ABIS) + (page > 0 ? " · 内存页 " + page / 1024 + " KB" : "");
    }
}
