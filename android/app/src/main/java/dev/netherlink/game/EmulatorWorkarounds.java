package dev.netherlink.game;

import android.os.Looper;
import android.os.Process;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/**
 * 已知卡死的精确规避：dev 版崩溃收集 SDK 的 AndroidCrashHandler.checkBlueStacks（模拟器检测）
 * 会 fork 子进程并等待它；在 x86_64 模拟器的 ARM 翻译下子进程不会退出，主线程永久阻塞在 onCreate。
 *
 * 看门狗只在"主线程栈顶连续若干次停在 checkBlueStacks"时，结束本进程 fork 出的子进程，并写入启动证据。
 * 不满足条件时不做任何事，因此在不会卡住的真机上不会触发。
 */
final class EmulatorWorkarounds {
    private static final String BLOCKING_FRAME = "checkBlueStacks";
    private static final long POLL_MS = 2_000;
    private static final int REQUIRED_HITS = 3;     // 连续 3 次（约 6 秒）
    private static final long GIVE_UP_MS = 120_000; // 2 分钟后停止观察

    private EmulatorWorkarounds() {}

    private static boolean started;

    static synchronized void startWatchdog() {
        if (started) {
            return;
        }
        started = true;
        Thread watchdog = new Thread(EmulatorWorkarounds::watch, "nl-startup-watchdog");
        watchdog.setDaemon(true);
        watchdog.start();
    }

    private static void watch() {
        Thread main = Looper.getMainLooper().getThread();
        long deadline = System.currentTimeMillis() + GIVE_UP_MS;
        int hits = 0;
        while (System.currentTimeMillis() < deadline) {
            try {
                Thread.sleep(POLL_MS);
            } catch (InterruptedException e) {
                return;
            }
            boolean blocked = false;
            for (StackTraceElement frame : main.getStackTrace()) {
                if (BLOCKING_FRAME.equals(frame.getMethodName())) {
                    blocked = true;
                    break;
                }
            }
            hits = blocked ? hits + 1 : 0;
            if (hits >= REQUIRED_HITS) {
                org.json.JSONArray killed = killChildren();
                Bootstrap.record("workaround_check_bluestacks", Bootstrap.detail(
                        "blocked_ms", hits * POLL_MS, "killed_children", killed));
                hits = 0;
            }
        }
    }

    /** 结束父进程为本进程的所有进程（同 uid，应用有权限）。 */
    private static org.json.JSONArray killChildren() {
        org.json.JSONArray killed = new org.json.JSONArray();
        int self = Process.myPid();
        File[] entries = new File("/proc").listFiles();
        if (entries == null) {
            return killed;
        }
        for (File entry : entries) {
            String name = entry.getName();
            if (!name.chars().allMatch(Character::isDigit)) {
                continue;
            }
            try {
                String stat = new String(Files.readAllBytes(new File(entry, "stat").toPath()), StandardCharsets.UTF_8);
                // 格式：pid (comm) state ppid ...；comm 可能含空格，从最后一个 ')' 之后解析
                String[] fields = stat.substring(stat.lastIndexOf(')') + 2).split(" ");
                if (Integer.parseInt(fields[1]) == self) {
                    int pid = Integer.parseInt(name);
                    Process.killProcess(pid);
                    killed.put(pid);
                }
            } catch (Exception ignored) {
                // 进程可能已退出，或不是本 uid 的进程
            }
        }
        return killed;
    }
}
