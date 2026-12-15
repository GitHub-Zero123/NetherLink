package dev.netherlink.game;

import android.os.Process;
import android.os.SystemClock;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.IOException;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * 启动证据记录：每个阶段写一行 JSON 到 <session>/bootstrap.jsonl，并同步到 logcat（tag NetherLink）。
 * 每行都立即落盘，进程随后崩溃也不会丢失。
 *
 * 注意：应用类加载器与游戏类加载器各有一份本类，静态状态互不共享，两边都要调用 open。
 */
public final class Bootstrap {
    public static final String TAG = "NetherLink";

    private static File file;
    private static String loaderName = "unknown";
    private static volatile Sink sink;

    /** 证据的附加出口：游戏进程中由 AgentLink 转发给 agent。 */
    public interface Sink {
        void onRecord(String stage, JSONObject detail);
    }

    public static void setSink(Sink value) {
        sink = value;
    }

    private Bootstrap() {}

    public static synchronized void open(String sessionDir, String loader) {
        loaderName = loader;
        if (sessionDir == null || sessionDir.isEmpty()) {
            file = null;
            return;
        }
        File dir = new File(sessionDir);
        if (!dir.isDirectory() && !dir.mkdirs()) {
            Log.w(TAG, "cannot create session dir " + sessionDir);
        }
        file = new File(dir, "bootstrap.jsonl");
    }

    public static void record(String stage) {
        record(stage, null);
    }

    public static synchronized void record(String stage, JSONObject detail) {
        JSONObject row = new JSONObject();
        try {
            row.put("t", System.currentTimeMillis());
            row.put("uptime_ms", SystemClock.uptimeMillis());
            row.put("pid", Process.myPid());
            row.put("process", android.app.Application.getProcessName()); // API 28+；myProcessName 要 33
            row.put("loader", loaderName);
            row.put("stage", stage);
            if (detail != null) {
                row.put("detail", detail);
            }
        } catch (JSONException ignored) {
            // put 只在非法数值时抛出，这里不会发生
        }
        String line = row.toString();
        Log.i(TAG, line);
        Sink current = sink;
        if (current != null) {
            current.onRecord(stage, detail);
        }
        if (file == null) {
            return;
        }
        try (FileOutputStream out = new FileOutputStream(file, true)) {
            out.write((line + "\n").getBytes(StandardCharsets.UTF_8));
            out.getFD().sync();
        } catch (IOException e) {
            Log.w(TAG, "cannot write bootstrap record", e);
        }
    }

    public static JSONObject detail(Object... keyValues) {
        JSONObject object = new JSONObject();
        for (int index = 0; index + 1 < keyValues.length; index += 2) {
            try {
                object.put(String.valueOf(keyValues[index]), keyValues[index + 1]);
            } catch (JSONException ignored) {
                // 同上
            }
        }
        return object;
    }

    public static JSONObject error(Throwable error) {
        StringWriter trace = new StringWriter();
        error.printStackTrace(new PrintWriter(trace));
        List<String> causes = new ArrayList<>();
        for (Throwable cause = error; cause != null && causes.size() < 8; cause = cause.getCause()) {
            causes.add(cause.getClass().getName() + ": " + cause.getMessage());
        }
        return detail("type", error.getClass().getName(), "message", String.valueOf(error.getMessage()),
                "causes", new org.json.JSONArray(causes), "stack", trace.toString());
    }

    /** 从 /proc/self/maps 找出已映射的原生库路径，用来证明库实际从哪里加载。 */
    public static org.json.JSONArray mappedLibraries(String... names) {
        org.json.JSONArray found = new org.json.JSONArray();
        List<String> seen = new ArrayList<>();
        try (BufferedReader reader = new BufferedReader(new FileReader("/proc/self/maps"))) {
            String line;
            while ((line = reader.readLine()) != null) {
                int slash = line.indexOf('/');
                if (slash < 0) {
                    continue;
                }
                String path = line.substring(slash);
                for (String name : names) {
                    if (path.endsWith("/" + name) && !seen.contains(path)) {
                        seen.add(path);
                        found.put(path);
                    }
                }
            }
        } catch (IOException e) {
            found.put("error: " + e);
        }
        return found;
    }
}
