package dev.netherlink.app;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Process;
import android.text.InputType;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Locale;

import dev.netherlink.BuildConfig;
import dev.netherlink.agent.NativeAgent;
import dev.netherlink.game.GameContract;
import dev.netherlink.runtime.DevRuntime;

/**
 * M0 宿主的待命页：检测并确认 dev 运行时、启动游戏、查看最近一次启动证据。
 * 保持在前台时，从这里启动游戏属于前台启动，不受 Android 10+ 后台启动限制。
 */
public final class LauncherActivity extends Activity {
    private static final String GAME_PROCESS_SUFFIX = ":game";
    private static final int MAX_LOG_CHARS = 60_000;

    /**
     * 仅 debug 构建：供开发机上的自动化（模拟器 + adb）直接触发一次启动。
     * am start -n dev.netherlink/.app.LauncherActivity -a dev.netherlink.debug.LAUNCH --ez confirm true --es params "..."
     * release 构建忽略该 action；正式产品中由 PC 经 agent 链路触发启动。
     */
    private static final String ACTION_DEBUG_LAUNCH = "dev.netherlink.debug.LAUNCH";

    private TextView runtimeView;
    private Button confirmButton;
    private Button launchButton;
    private EditText paramsInput;
    private TextView sessionView;
    private DevRuntime.Info runtime;
    private String debugWorldId;
    private String debugScript;
    private int debugRuntimePort;
    private String debugRuntimeToken;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(buildLayout());
        handleDebugIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleDebugIntent(intent);
    }

    private void handleDebugIntent(Intent intent) {
        if (!BuildConfig.DEBUG || intent == null || !ACTION_DEBUG_LAUNCH.equals(intent.getAction())) {
            return;
        }
        refresh();
        if (runtime == null) {
            return;
        }
        if (intent.getBooleanExtra("confirm", false) && !DevRuntime.isConfirmed(this, runtime)) {
            DevRuntime.confirm(this, runtime);
        }
        String params = intent.getStringExtra("params");
        paramsInput.setText(params == null ? "" : params);
        debugWorldId = intent.getStringExtra("world");
        debugScript = intent.getStringExtra("script");
        debugRuntimePort = intent.getIntExtra("runtime_port", 0);
        debugRuntimeToken = intent.getStringExtra("runtime_token");
        launchGame();
    }

    @Override
    protected void onResume() {
        super.onResume();
        refresh();
    }

    private View buildLayout() {
        int pad = dp(16);
        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        column.setPadding(pad, pad, pad, pad);

        TextView title = new TextView(this);
        title.setText("NetherLink · M0 宿主");
        title.setTextSize(22);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        column.addView(title);

        runtimeView = monospace();
        column.addView(runtimeView);

        confirmButton = new Button(this);
        confirmButton.setOnClickListener(v -> onConfirmClicked());
        column.addView(confirmButton);

        TextView paramsLabel = new TextView(this);
        paramsLabel.setText("params（交给 dev 版 MainActivity 的 nativeLaunchCommand；留空则不传）");
        paramsLabel.setPadding(0, dp(12), 0, 0);
        column.addView(paramsLabel);

        paramsInput = new EditText(this);
        paramsInput.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE);
        paramsInput.setTypeface(Typeface.MONOSPACE);
        paramsInput.setHint("例如 config=\"/path/dev_config.cppconfig\"");
        column.addView(paramsInput);

        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        launchButton = new Button(this);
        launchButton.setText("启动游戏");
        launchButton.setOnClickListener(v -> launchGame());
        actions.addView(launchButton);
        Button killButton = new Button(this);
        killButton.setText("结束游戏进程");
        killButton.setOnClickListener(v -> {
            killGameProcess();
            refresh();
        });
        actions.addView(killButton);
        Button refreshButton = new Button(this);
        refreshButton.setText("刷新");
        refreshButton.setOnClickListener(v -> refresh());
        actions.addView(refreshButton);
        column.addView(actions);

        TextView sessionLabel = new TextView(this);
        sessionLabel.setText("最近一次启动证据（bootstrap.jsonl）");
        sessionLabel.setTypeface(Typeface.DEFAULT_BOLD);
        sessionLabel.setPadding(0, dp(12), 0, 0);
        column.addView(sessionLabel);

        sessionView = monospace();
        sessionView.setTextIsSelectable(true);
        column.addView(sessionView);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(column);
        return scroll;
    }

    /** 游戏进程依赖 ResourcesLoader（API 30）。 */
    private static final int MIN_HOST_SDK = 30;

    private void refresh() {
        if (android.os.Build.VERSION.SDK_INT < MIN_HOST_SDK) {
            runtimeView.setText("NetherLink 需要 Android 11 或更高版本（当前 API " + android.os.Build.VERSION.SDK_INT + "）");
            confirmButton.setEnabled(false);
            launchButton.setEnabled(false);
            return;
        }
        try {
            runtime = DevRuntime.detect(this);
        } catch (DevRuntime.NotInstalledException e) {
            runtime = null;
            runtimeView.setText(e.getMessage() + "\n请先在手机上安装 dev 版。");
        }
        if (runtime != null) {
            boolean confirmed = DevRuntime.isConfirmed(this, runtime);
            runtimeView.setText(String.join("\n",
                    "Agent       " + agentDescription(),
                    "包名        " + runtime.packageName,
                    "版本        " + runtime.versionName + " (" + runtime.versionCode + ")",
                    "已适配      " + (runtime.supported ? "是" : "否（此版本未适配，不会启动）"),
                    "签名 SHA256 " + runtime.signerSha256,
                    "APK         " + runtime.sourceDir,
                    "拆分 APK    " + (runtime.splitSourceDirs.length == 0 ? "无" : Arrays.toString(runtime.splitSourceDirs)),
                    "原生库目录  " + runtime.nativeLibraryDir,
                    "引擎库      " + (runtime.engineLibraryPresent ? "libminecraftpe.so 存在" : "未找到 libminecraftpe.so"),
                    "游戏主题    0x" + Integer.toHexString(runtime.gameActivityTheme),
                    "用户确认    " + (confirmed ? "已确认" : "未确认")));
            confirmButton.setText(confirmed ? "撤销确认" : "确认使用此运行时");
            confirmButton.setEnabled(true);
            launchButton.setEnabled(confirmed && runtime.supported && runtime.engineLibraryPresent);
        } else {
            confirmButton.setText("确认使用此运行时");
            confirmButton.setEnabled(false);
            launchButton.setEnabled(false);
        }
        sessionView.setText(readLatestSession());
    }

    private void onConfirmClicked() {
        if (runtime == null) {
            return;
        }
        if (DevRuntime.isConfirmed(this, runtime)) {
            DevRuntime.revoke(this);
            refresh();
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle("使用已安装的 dev 版运行游戏？")
                .setMessage("NetherLink 将在自己的进程中加载以下应用的代码、资源和原生库，不会修改或复制它：\n\n"
                        + runtime.packageName + "\n版本 " + runtime.versionName
                        + "\n签名 SHA-256\n" + runtime.signerSha256
                        + "\n\n版本或签名变化后需要重新确认。")
                .setPositiveButton("确认", (dialog, which) -> {
                    DevRuntime.confirm(this, runtime);
                    refresh();
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void launchGame() {
        // 重新解析，避免使用过期路径或未确认的运行时
        refresh();
        if (runtime == null || !runtime.supported || !DevRuntime.isConfirmed(this, runtime)) {
            return;
        }
        // 每次都在全新的游戏进程里启动：同一进程内不能用第二个类加载器重复加载引擎库。
        killGameProcess();

        File sessions = getExternalFilesDir("sessions");
        String sessionId = "s-" + new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
        File sessionDir = new File(sessions, sessionId);
        if (!sessionDir.mkdirs()) {
            sessionView.setText("无法创建会话目录 " + sessionDir);
            return;
        }

        Bundle env = new Bundle();
        env.putString("NL_SESSION_ID", sessionId);
        env.putString("NL_ENV_PROBE", "netherlink-env-ok"); // 验证第 3 项：游戏内 os.getenv 能否读到

        Intent intent = new Intent()
                .setClassName(this, GameContract.DECLARED_ACTIVITY)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .putExtra(GameContract.EXTRA_SESSION_DIR, sessionDir.getAbsolutePath())
                .putExtra(GameContract.EXTRA_RUNTIME_APK, runtime.sourceDir)
                .putExtra(GameContract.EXTRA_RUNTIME_SPLITS, runtime.splitSourceDirs)
                .putExtra(GameContract.EXTRA_RUNTIME_LIB_DIR, runtime.nativeLibraryDir)
                .putExtra(GameContract.EXTRA_RUNTIME_VERSION_CODE, runtime.versionCode)
                .putExtra(GameContract.EXTRA_RUNTIME_THEME, runtime.gameActivityTheme)
                .putExtra(GameContract.EXTRA_WORLD_ID, debugWorldId != null ? debugWorldId : GameContract.DEFAULT_WORLD_ID)
                .putExtra(GameContract.EXTRA_WORLD_NAME, GameContract.DEFAULT_WORLD_NAME)
                .putExtra(GameContract.EXTRA_ENV, env);
        if (BuildConfig.DEBUG && debugRuntimePort > 0 && debugRuntimeToken != null) {
            intent.putExtra(GameContract.EXTRA_RUNTIME_PORT, debugRuntimePort);
            intent.putExtra(GameContract.EXTRA_RUNTIME_TOKEN, debugRuntimeToken);
        }
        if (BuildConfig.DEBUG && debugScript != null) {
            intent.putExtra(GameContract.EXTRA_DEBUG_SCRIPT, debugScript);
        }
        String params = paramsInput.getText().toString().trim();
        if (!params.isEmpty()) {
            intent.putExtra(GameContract.EXTRA_ENGINE_PARAMS, params);
        }
        startActivity(intent);
    }

    private void killGameProcess() {
        ActivityManager manager = getSystemService(ActivityManager.class);
        List<ActivityManager.RunningAppProcessInfo> processes = manager.getRunningAppProcesses();
        if (processes == null) {
            return;
        }
        String target = getPackageName() + GAME_PROCESS_SUFFIX;
        for (ActivityManager.RunningAppProcessInfo process : processes) {
            if (target.equals(process.processName)) {
                Process.killProcess(process.pid);
            }
        }
    }

    private String readLatestSession() {
        File sessions = getExternalFilesDir("sessions");
        File[] dirs = sessions == null ? null : sessions.listFiles(File::isDirectory);
        if (dirs == null || dirs.length == 0) {
            return "（还没有启动记录）";
        }
        Arrays.sort(dirs, (a, b) -> b.getName().compareTo(a.getName()));
        File log = new File(dirs[0], "bootstrap.jsonl");
        StringBuilder text = new StringBuilder(dirs[0].getAbsolutePath()).append('\n');
        if (!log.isFile()) {
            return text.append("（没有 bootstrap.jsonl：游戏进程可能尚未启动）").toString();
        }
        try {
            String content = new String(Files.readAllBytes(log.toPath()), StandardCharsets.UTF_8);
            if (content.length() > MAX_LOG_CHARS) {
                content = "…（只显示末尾）\n" + content.substring(content.length() - MAX_LOG_CHARS);
            }
            return text.append(content).toString();
        } catch (IOException e) {
            return text.append("读取失败：").append(e).toString();
        }
    }

    private static String agentDescription() {
        try {
            return "libnetherlink_agent " + NativeAgent.version() + " (" + NativeAgent.abi() + ")";
        } catch (UnsatisfiedLinkError error) {
            return "原生库加载失败：" + error.getMessage();
        }
    }

    private TextView monospace() {
        TextView view = new TextView(this);
        view.setTypeface(Typeface.MONOSPACE);
        view.setTextSize(12);
        view.setPadding(0, dp(8), 0, dp(8));
        return view;
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
