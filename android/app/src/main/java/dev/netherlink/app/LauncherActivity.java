package dev.netherlink.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;

import dev.netherlink.BuildConfig;
import dev.netherlink.R;
import dev.netherlink.agent.AgentService;
import dev.netherlink.agent.ConnectionPresets;
import dev.netherlink.agent.Readiness;
import dev.netherlink.app.scan.ScannerActivity;
import dev.netherlink.app.ui.Palette;
import dev.netherlink.app.ui.Ui;
import dev.netherlink.runtime.DevRuntime;

/**
 * 主页（待命页）：电脑连接、游戏状态、就绪条件。所有状态来自 agent 的推送，界面只展示和转发操作。
 *
 * 打开 App 绝不自动启动游戏。两条路线：AI 路线的游戏由电脑上的 AI（经 agent）启动和关闭，这里只能停止；
 * 用户调试路线由"开发者调试"卡片启动原版 dev 应用，配合悬浮控制台（design.md §16）。
 * 保持在前台时，从这里启动游戏属于前台启动，不受 Android 10+ 后台启动限制；屏幕常亮。
 */
public final class LauncherActivity extends NlActivity implements AgentClient.Observer {
    /**
     * 仅 debug 构建：供开发机上的自动化（模拟器 + adb）直接触发一次启动。
     * am start -n dev.netherlink/.app.LauncherActivity -a dev.netherlink.debug.LAUNCH --ez confirm true --es params "..."
     */
    private static final String ACTION_DEBUG_LAUNCH = "dev.netherlink.debug.LAUNCH";
    private static final int REQUEST_SCAN = 10;

    private final Handler main = new Handler(Looper.getMainLooper());
    private Ui ui;
    private AgentClient client;
    private JSONObject state;

    private LinearLayout pcCard;
    private LinearLayout gameCard;
    private LinearLayout debugCard;
    private String debugKey;
    private LinearLayout readinessCard;
    private TextView footer;
    private TextView pcSubtitle;
    private TextView pcLatency;
    private AlertDialog connectionDetails;
    private TextView gameSubtitle;
    private String pcKey;
    private String gameKey;
    private String readinessKey;
    private boolean busy;
    private boolean satisfiedExpanded;

    private final Runnable ticker = new Runnable() {
        @Override
        public void run() {
            updateLiveTexts();
            main.postDelayed(this, 1000);
        }
    };

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        boolean fromHistory = (getIntent().getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0;
        boolean debugLaunch = saved == null && !fromHistory && isDebugLaunch(getIntent());
        String pairingRequest = saved == null && !fromHistory ? pairingRequest(getIntent()) : null;
        if (!debugLaunch && !Onboarding.isDone(this)) {
            Intent onboarding = new Intent(this, OnboardingActivity.class);
            if (pairingRequest != null) {
                // 向导走到"连接电脑"一步时再请用户确认
                onboarding.putExtra(OnboardingActivity.EXTRA_PAIRING_URI, pairingRequest)
                        .putExtra(OnboardingActivity.EXTRA_PAIRING_EXTERNAL, true);
            }
            startActivity(onboarding);
            finish();
            return;
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        ui = new Ui(this, Palette.of(this));
        Screens.applyWindow(this, ui.palette);
        setContentView(buildLayout());
        client = new AgentClient(this, this);
        // 开发用的启动意图只在首次创建时处理一次；从最近任务恢复、带保存状态重建时系统会重放它，一律忽略
        if (debugLaunch) {
            handleDebugLaunch(getIntent());
        }
        if (pairingRequest != null) {
            openPairing(pairingRequest, false, true);
        }
        consumeIntent();
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        boolean fromHistory = (intent.getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0;
        if (!fromHistory && isDebugLaunch(intent)) {
            handleDebugLaunch(intent);
        }
        String pairingRequest = fromHistory ? null : pairingRequest(intent);
        if (pairingRequest != null) {
            openPairing(pairingRequest, false, true);
        }
        consumeIntent();
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (client != null) {
            client.connect();
            main.post(ticker);
        }
    }

    @Override
    protected void onStop() {
        main.removeCallbacks(ticker);
        if (client != null) {
            client.disconnect();
        }
        super.onStop();
    }

    private void consumeIntent() {
        setIntent(new Intent(Intent.ACTION_MAIN).setClass(this, LauncherActivity.class));
    }

    /**
     * 电脑经 adb 发来的配对请求（nlk pair --usb）：am start -a VIEW -d "netherlink://pair?..." -n 本应用。
     * 只取出 URI，是否连接由用户在确认对话框里决定。
     */
    private static String pairingRequest(Intent intent) {
        if (intent == null || !Intent.ACTION_VIEW.equals(intent.getAction()) || intent.getData() == null) {
            return null;
        }
        String uri = intent.getDataString();
        return uri != null && uri.regionMatches(true, 0, "netherlink://pair?", 0, "netherlink://pair?".length()) ? uri : null;
    }

    private static boolean isDebugLaunch(Intent intent) {
        return BuildConfig.DEBUG && intent != null && ACTION_DEBUG_LAUNCH.equals(intent.getAction());
    }

    private void handleDebugLaunch(Intent intent) {
        try {
            DevRuntime.Info runtime = DevRuntime.detect(this);
            if (intent.getBooleanExtra("confirm", false) && !DevRuntime.isConfirmed(this, runtime)) {
                DevRuntime.confirm(this, runtime);
            }
        } catch (DevRuntime.NotInstalledException ignored) {
            // agent 会报告 runtime_not_installed
        }
        Intent launch = new Intent(AgentService.ACTION_LAUNCH_GAME)
                .putExtra(AgentService.EXTRA_ENGINE_PARAMS, intent.getStringExtra("params"))
                .putExtra(AgentService.EXTRA_WORLD_ID, intent.getStringExtra("world"))
                .putExtra(AgentService.EXTRA_DEBUG_SCRIPT, intent.getStringExtra("script"));
        AgentService.start(this, launch);
    }

    // ---- 布局 ----------------------------------------------------------------

    private View buildLayout() {
        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        scroll.setBackgroundColor(ui.palette.background);
        LinearLayout root = ui.column();
        root.setPadding(ui.dp(16), ui.dp(12), ui.dp(16), ui.dp(24));
        root.setClipToPadding(false); // 卡片阴影会超出内容区，不能按内边距裁剪
        scroll.addView(root);

        LinearLayout header = ui.row();
        header.setPadding(ui.dp(8), ui.dp(12), 0, ui.dp(8));
        LinearLayout titles = ui.column();
        titles.addView(ui.display("NetherLink"));
        titles.addView(ui.caption("让电脑上的 AI 驱动这部手机上的游戏"), ui.top(Ui.fill(), 6));
        header.addView(titles, Ui.weight());
        header.addView(ui.iconButton(R.drawable.ic_scan, "扫码连接电脑", v -> openScanner()));
        header.addView(ui.iconButton(R.drawable.ic_settings, "设置",
                v -> startActivity(new Intent(this, SettingsActivity.class))));
        root.addView(header);

        pcCard = ui.card();
        gameCard = ui.card();
        debugCard = ui.card();
        readinessCard = ui.card();
        root.addView(pcCard, ui.top(Ui.fill(), 16));
        root.addView(gameCard, ui.top(Ui.fill(), 12));
        root.addView(debugCard, ui.top(Ui.fill(), 12));
        root.addView(readinessCard, ui.top(Ui.fill(), 12));

        footer = ui.caption("");
        footer.setGravity(Gravity.CENTER);
        footer.setTextColor(ui.palette.textTertiary);
        root.addView(footer, ui.top(Ui.fill(), 20));

        renderLoading();
        return scroll;
    }

    private void renderLoading() {
        LinearLayout row = ui.row();
        row.addView(ui.spinner(20, ui.palette.accent), new LinearLayout.LayoutParams(ui.dp(20), ui.dp(20)));
        row.addView(ui.body("正在连接后台服务…"), ui.start(Ui.wrap(), 12));
        pcCard.addView(row);
        gameCard.setVisibility(View.GONE);
        debugCard.setVisibility(View.GONE);
        readinessCard.setVisibility(View.GONE);
    }

    // ---- 状态 ----------------------------------------------------------------

    @Override
    public void onState(JSONObject next) {
        state = next;
        gameCard.setVisibility(View.VISIBLE);
        debugCard.setVisibility(View.VISIBLE);
        readinessCard.setVisibility(View.VISIBLE);
        renderPc(next.optJSONObject("link"));
        renderGame(next.optJSONObject("game"), next.optJSONObject("runtime"));
        renderDebug(next.optJSONObject("console"), next.optJSONObject("runtime"), next.optJSONObject("game"));
        renderReadiness(next.optJSONArray("readiness"), next.optJSONObject("runtime"));
        JSONObject agent = next.optJSONObject("agent");
        if (agent != null) {
            footer.setText("NetherLink " + agent.optString("version") + " · " + agent.optString("abi"));
        }
        updateLiveTexts();
    }

    private void renderPc(JSONObject link) {
        if (link == null) {
            link = new JSONObject();
        }
        String linkState = link.optString("state", "idle");
        boolean configured = link.optBoolean("configured");
        JSONObject pc = link.optJSONObject("pc");
        JSONObject lastError = link.optJSONObject("last_error");
        String key = linkState + "|" + configured + "|" + (pc != null ? pc.optString("name") : "")
                + "|" + (lastError != null ? lastError.optString("code") : "");
        key += "|" + link.optJSONObject("profile") + "|" + link.opt("discovered");
        if (key.equals(pcKey)) {
            return;
        }
        pcKey = key;
        pcCard.removeAllViews();
        Palette p = ui.palette;

        String title;
        int badgeBg = p.accentContainer;
        int badgeFg = p.onAccentContainer;
        TextView pill = null;
        boolean online = "online".equals(linkState);
        if (online) {
            title = pc != null ? pc.optString("name", "电脑") : "电脑";
            badgeBg = p.successContainer;
            badgeFg = p.success;
            pill = ui.pill("延迟测量中", p.successContainer, p.success);
        } else if ("rejected".equals(linkState) || "timed_out".equals(linkState)) {
            title = "timed_out".equals(linkState) ? Format.linkTitle(linkState) : "电脑拒绝了连接";
            badgeBg = p.dangerContainer;
            badgeFg = p.danger;
            pill = ui.pill("需要重新配对", p.dangerContainer, p.danger);
        } else if (configured) {
            title = Format.linkTitle(linkState);
            badgeBg = p.surfaceHigh;
            badgeFg = p.textSecondary;
            pill = ui.pill("离线", p.warningContainer, p.warning);
        } else {
            title = "还没有连接电脑";
        }
        pcSubtitle = ui.caption("");
        pcLatency = online ? pill : null;
        if (online) {
            pcCard.addView(connectedHeader(title));
        } else {
            pcCard.addView(header(R.drawable.ic_computer, badgeBg, badgeFg, "电脑", title, pcSubtitle, pill));
            pcSubtitle.setSingleLine(false);
            pcSubtitle.setEllipsize(null);
        }

        ConnectionPresets presets = profile(link);
        if (!presets.items.isEmpty()) {
            ConnectionPresets.Item selected = presets.find(presets.selection);
            String mode = selected == null ? "自动" : selected.title();
            pcCard.addView(ui.button("当前连接 · " + mode, Ui.ButtonStyle.OUTLINED, v -> {
                JSONObject latest = state.optJSONObject("link");
                if (latest != null) new PresetDialog(this, ui, client, profile(latest), latest).show();
            }), ui.top(Ui.fill(), 16));
        }

        if ("timed_out".equals(linkState)) {
            pcCard.addView(scanActions("重新扫码"), ui.top(Ui.fill(), 16));
        } else if (!configured) {
            TextView hint = ui.body("在电脑上让 AI 运行 nlk pair，扫描弹出窗口里的二维码，或输入窗口下方的配对码。之后手机会自动连接，不需要再操作。");
            pcCard.addView(hint, ui.top(Ui.fill(), 16));
            pcCard.addView(scanActions("扫码连接"), ui.top(Ui.fill(), 16));
        } else if ("rejected".equals(linkState)) {
            pcCard.addView(ui.body("这台电脑不再认可这部手机。请在电脑上重新发起配对，然后扫码或输入配对码。"), ui.top(Ui.fill(), 16));
            pcCard.addView(scanActions("重新扫码"), ui.top(Ui.fill(), 16));
        } else {
            // 与游戏卡片一致：左侧说明，右侧操作
            LinearLayout actions = ui.row();
            TextView note = ui.caption(online ? "断线后会自动重连" : "仅在所选路线可用时连接");
            note.setTextColor(p.textTertiary);
            actions.addView(note, Ui.weight());
            actions.addView(ui.button("取消配对", Ui.ButtonStyle.OUTLINED, v -> confirmDisconnect()), ui.start(Ui.wrap(), 12));
            pcCard.addView(actions, ui.top(Ui.fill(), 16));
        }
    }

    // 延迟和标题分行，电脑名和地址都可使用图标右边的全部宽度。
    private View connectedHeader(String name) {
        Palette p = ui.palette;
        LinearLayout row = ui.row();
        row.setBackground(ui.pressable(0, 14));
        row.setOnClickListener(v -> showConnectionDetails());
        row.setFocusable(true);
        row.addView(ui.badge(R.drawable.ic_computer, p.successContainer, p.success));
        LinearLayout info = ui.column();
        LinearLayout status = ui.row();
        status.addView(ui.label("已连接电脑"), Ui.weight());
        status.addView(pcLatency, Ui.wrap());
        status.addView(ui.icon(R.drawable.ic_chevron_right, 18, p.textTertiary), ui.start(Ui.wrap(), 6));
        info.addView(status, Ui.fill());
        info.addView(ui.text(name, 18, p.text, true), ui.top(Ui.fill(), 5));
        info.addView(pcSubtitle, ui.top(Ui.fill(), 4));
        row.addView(info, ui.start(Ui.weight(), 14));
        return row;
    }

    private static String latency(JSONObject link) {
        Object ms = link.opt("rtt_ms");
        return ms instanceof Number ? "延迟 " + ms + " ms" : "延迟测量中";
    }

    private static String connectionInfo(JSONObject link) {
        if (link == null || !"online".equals(link.optString("state"))) return "连接已断开";
        JSONObject pc = link.optJSONObject("pc");
        JSONObject transport = link.optJSONObject("transport");
        ConnectionPresets presets = profile(link);
        String uri = link.optString("endpoint");
        ConnectionPresets.Item item = presets.find(uri);
        String address = uri.replace("nl+tcp://", "");
        String remote = transport == null ? "" : transport.optString("remote");
        String mode = ConnectionPresets.AUTO.equals(presets.selection) ? "自动选择" : "手动指定";
        String preset = item == null || (item.name.isEmpty() && !item.usb()) ? "" : " · " + item.title();
        return "电脑名称\n" + (pc == null ? "电脑" : pc.optString("name", "电脑"))
                + "\n\n连接方式\n" + mode + preset
                + "\n\n连接地址\n" + address
                + (remote.isEmpty() || remote.equals(address) ? "" : "\n\n实际连接地址\n" + remote)
                + "\n\n" + latency(link) + "    ·    已连接 " + Format.duration(link.optLong("connected_ms"));
    }

    private void showConnectionDetails() {
        if (state == null || connectionDetails != null) return;
        connectionDetails = new AlertDialog.Builder(this)
                .setTitle("连接详情")
                .setMessage(connectionInfo(state.optJSONObject("link")))
                .setPositiveButton("关闭", null)
                .setOnDismissListener(d -> connectionDetails = null)
                .show();
    }

    private static ConnectionPresets profile(JSONObject link) {
        JSONObject data = link.optJSONObject("profile");
        try {
            if (data != null) return ConnectionPresets.from(data);
        } catch (org.json.JSONException ignored) {}
        return new ConnectionPresets();
    }

    private void renderGame(JSONObject game, JSONObject runtime) {
        if (game == null) {
            game = new JSONObject();
        }
        String phase = game.optString("phase", "none");
        boolean runtimeReady = runtime != null && runtime.optBoolean("confirmed") && runtime.optBoolean("usable");
        JSONObject exit = game.optJSONObject("exit");
        String key = phase + "|" + game.optString("session") + "|" + runtimeReady + "|" + busy
                + "|" + (exit != null ? exit.optString("reason") + exit.optString("system_reason") : "");
        if (key.equals(gameKey)) {
            return;
        }
        gameKey = key;
        gameCard.removeAllViews();
        Palette p = ui.palette;

        String title;
        TextView pill = null;
        int badgeBg = p.surfaceHigh;
        int badgeFg = p.textSecondary;
        boolean running = false;
        boolean starting = false;
        switch (phase) {
            case "launching":
                title = "正在启动";
                pill = ui.pill("启动中", p.accentContainer, p.onAccentContainer);
                starting = true;
                break;
            case "loading":
                title = "正在进入世界";
                pill = ui.pill("加载中", p.accentContainer, p.onAccentContainer);
                starting = true;
                running = true;
                break;
            case "reattaching":
                title = "正在恢复连接";
                pill = ui.pill("恢复中", p.warningContainer, p.warning);
                starting = true;
                running = true;
                break;
            case "in_world":
                title = "运行中";
                pill = ui.pill("世界中", p.successContainer, p.success);
                badgeBg = p.successContainer;
                badgeFg = p.success;
                running = true;
                break;
            default:
                title = "未运行";
                if (exit != null && isAbnormal(exit.optString("reason"))) {
                    pill = ui.pill("异常退出", p.dangerContainer, p.danger);
                }
                break;
        }
        if (starting) {
            badgeBg = p.accentContainer;
            badgeFg = p.onAccentContainer;
        }
        gameSubtitle = ui.caption("");
        gameCard.addView(header(R.drawable.ic_cube, badgeBg, badgeFg, "游戏", title, gameSubtitle, pill));

        if (!runtimeReady) {
            LinearLayout notice = noticeRow(R.drawable.ic_alert, p.warning, p.warningContainer,
                    runtime != null && runtime.optBoolean("installed") ? "需要先确认使用手机上的 dev 版" : "没有找到 dev 版（我的世界测试版）");
            notice.setOnClickListener(v -> startActivity(new Intent(this, OnboardingActivity.class)));
            gameCard.addView(notice, ui.top(Ui.fill(), 16));
            return;
        }

        // 这张卡片只属于 AI 路线：空闲时没有启动按钮（自己测试用下面的"开发者调试"，手动测 AI 路线在诊断页）
        LinearLayout actions = ui.row();
        TextView note = ui.caption(running || starting ? "由电脑上的 AI 控制" : "由电脑上的 AI 启动和关闭");
        note.setTextColor(p.textTertiary);
        actions.addView(note, Ui.weight());
        if (running || starting) {
            TextView button = ui.button("停止游戏", Ui.ButtonStyle.OUTLINED, v -> stopGame());
            ui.setEnabled(button, !busy);
            actions.addView(button, ui.start(Ui.wrap(), 12));
        }
        gameCard.addView(actions, ui.top(Ui.fill(), 16));
    }

    /** 用户调试路线（design.md §16）：启动原版 dev 应用，悬浮控制台看日志、执行代码。 */
    private void renderDebug(JSONObject console, JSONObject runtime, JSONObject game) {
        if (console == null) {
            console = new JSONObject();
        }
        boolean enabled = console.optBoolean("enabled");
        boolean connected = console.optBoolean("connected");
        boolean permission = console.optBoolean("overlay_permission");
        boolean installed = runtime != null && runtime.optBoolean("installed");
        String phase = game != null ? game.optString("phase", "none") : "none";
        boolean aiActive = !"none".equals(phase) && !"exited".equals(phase) && !phase.isEmpty();
        String key = enabled + "|" + connected + "|" + permission + "|" + installed + "|" + aiActive + "|" + console.optString("client");
        if (key.equals(debugKey)) {
            return;
        }
        debugKey = key;
        debugCard.removeAllViews();
        Palette p = ui.palette;

        String title;
        TextView pill = null;
        int badgeBg = p.surfaceHigh;
        int badgeFg = p.textSecondary;
        if (enabled && connected) {
            String client = console.optString("client", "");
            title = "控制台已连接游戏";
            pill = ui.pill("已连接", p.successContainer, p.success);
            badgeBg = p.successContainer;
            badgeFg = p.success;
            if (!client.isEmpty()) {
                title = "已连接 " + client;
            }
        } else if (enabled) {
            title = "控制台已开启";
            pill = ui.pill("等待游戏", p.accentContainer, p.onAccentContainer);
            badgeBg = p.accentContainer;
            badgeFg = p.onAccentContainer;
        } else {
            title = "自己测试 Mod";
        }
        TextView subtitle = ui.caption(enabled && !connected ? "在游戏里进入世界后自动连接" : "原版 dev 应用 · 悬浮控制台");
        debugCard.addView(header(R.drawable.ic_terminal, badgeBg, badgeFg, "开发者调试", title, subtitle, pill));

        if (!enabled) {
            TextView intro = ui.body("打开手机上原版的我的世界测试版，登录开发者账号运行已发布的 Mod。悬浮控制台实时显示日志，也能在客户端或服务端执行代码。");
            debugCard.addView(intro, ui.top(Ui.fill(), 16));
        }
        if (!permission) {
            LinearLayout notice = noticeRow(R.drawable.ic_layers, p.warning, p.warningContainer, "需要允许“显示在其他应用上层”，才能显示悬浮控制台");
            notice.setOnClickListener(v -> startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    android.net.Uri.parse("package:" + getPackageName()))));
            debugCard.addView(notice, ui.top(Ui.fill(), 16));
        }

        LinearLayout actions = ui.row();
        if (enabled) {
            actions.addView(ui.button("关闭控制台", Ui.ButtonStyle.OUTLINED, v -> setConsole(false)));
        } else {
            actions.addView(ui.button("只开控制台", Ui.ButtonStyle.TEXT, v -> setConsole(true)));
        }
        actions.addView(new View(this), new LinearLayout.LayoutParams(0, 0, 1f)); // 占位：高度必须为 0，WRAP_CONTENT 的空 View 会撑满父布局
        TextView launch = ui.button("启动 dev 版", Ui.ButtonStyle.FILLED, v -> launchDevApp());
        ui.setEnabled(launch, installed && !aiActive);
        actions.addView(launch, ui.start(Ui.wrap(), 12));
        debugCard.addView(actions, ui.top(Ui.fill(), 16));
        if (aiActive) {
            TextView note = ui.caption("AI 正在使用游戏，结束后才能启动原版 dev 应用");
            note.setTextColor(p.textTertiary);
            debugCard.addView(note, ui.top(Ui.fill(), 8));
        }
    }

    private void setConsole(boolean enabled) {
        client.call(service -> service.setConsole(enabled), result -> {
            debugKey = null;
            if (state != null) {
                onState(state);
            }
        });
    }

    /** 打开控制台，再用原版 dev 应用自己的启动入口打开它（不注入、不修改）。 */
    private void launchDevApp() {
        Intent launch = getPackageManager().getLaunchIntentForPackage(dev.netherlink.runtime.DevRuntime.PACKAGE);
        if (launch == null) {
            new AlertDialog.Builder(this).setTitle("无法启动 dev 版")
                    .setMessage("没有找到我的世界测试版（" + dev.netherlink.runtime.DevRuntime.PACKAGE + "）")
                    .setPositiveButton("知道了", null).show();
            return;
        }
        client.call(service -> service.setConsole(true), result -> {
            launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            startActivity(launch);
        });
    }

    private void renderReadiness(JSONArray items, JSONObject runtime) {
        if (items == null) {
            return;
        }
        String key = items.toString();
        if (key.equals(readinessKey)) {
            return;
        }
        readinessKey = key;
        readinessCard.removeAllViews();
        Palette p = ui.palette;

        int missingRequired = 0;
        int pending = 0;
        for (int index = 0; index < items.length(); index++) {
            JSONObject item = items.optJSONObject(index);
            if (item != null && !"ok".equals(item.optString("state"))
                    && (item.optBoolean("required") || !"unknown".equals(item.optString("state")))) {
                pending++;
                if (item.optBoolean("required")) {
                    missingRequired++;
                }
            }
        }
        LinearLayout head = ui.row();
        head.addView(ui.title("就绪条件"), Ui.weight());
        if (pending == 0) {
            head.addView(ui.pill("已就绪", p.successContainer, p.success));
        } else {
            head.addView(ui.pill(pending + " 项待处理", missingRequired > 0 ? p.warningContainer : p.surfaceHigh,
                    missingRequired > 0 ? p.warning : p.textSecondary));
        }
        readinessCard.addView(head);
        if (pending > 0) {
            TextView intro = ui.caption("建议检查以下设置，方便后台运行和启动游戏。");
            readinessCard.addView(intro, ui.top(Ui.fill(), 8));
        }

        // 需要处理的项展开；已满足的折叠成一行，点开查看
        LinearLayout pendingList = ui.column();
        LinearLayout satisfiedList = ui.column();
        int satisfied = 0;
        for (int index = 0; index < items.length(); index++) {
            JSONObject item = items.optJSONObject(index);
            if (item == null) {
                continue;
            }
            String id = item.optString("id");
            String itemState = item.optString("state");
            ReadinessUi presentation = ReadinessUi.of(id);
            boolean ok = "ok".equals(itemState);
            int statusIcon = ok ? R.drawable.ic_check_circle : "unknown".equals(itemState) ? R.drawable.ic_help : R.drawable.ic_alert;
            int statusColor = ok ? p.success : item.optBoolean("required") ? p.warning : p.textTertiary;
            String subtitle = presentation.describe(itemState);
            if (Readiness.RUNTIME.equals(id) && ok && runtime != null) {
                subtitle = "dev 版 " + runtime.optString("version") + " · 已确认";
            }
            View.OnClickListener fix = ok ? null : v -> {
                if (Readiness.RUNTIME.equals(id)) {
                    startActivity(new Intent(this, OnboardingActivity.class));
                } else {
                    ReadinessUi.fix(this, id);
                }
            };
            LinearLayout row = ui.listRow(presentation.icon, ok ? p.textSecondary : statusColor, presentation.title, subtitle,
                    ui.icon(statusIcon, 22, statusColor), fix);
            if (ok) {
                satisfied++;
                satisfiedList.addView(row, Ui.fill());
            } else {
                pendingList.addView(row, Ui.fill());
            }
        }
        LinearLayout list = ui.column();
        list.addView(pendingList, Ui.fill());
        if (satisfied > 0) {
            satisfiedList.setVisibility(satisfiedExpanded ? View.VISIBLE : View.GONE);
            LinearLayout toggle = ui.row();
            toggle.setPadding(ui.dp(4), ui.dp(12), ui.dp(4), ui.dp(12));
            toggle.setBackground(ui.pressable(0, 16));
            toggle.setClickable(true);
            toggle.addView(ui.icon(R.drawable.ic_check_circle, 24, p.success));
            TextView label = ui.text("已满足 " + satisfied + " 项", 16, p.text, false);
            toggle.addView(label, ui.start(Ui.weight(), 16));
            android.widget.ImageView chevron = ui.icon(R.drawable.ic_chevron_right, 20, p.textTertiary);
            chevron.setRotation(satisfiedExpanded ? 270 : 90);
            toggle.addView(chevron, ui.start(new LinearLayout.LayoutParams(ui.dp(20), ui.dp(20)), 8));
            toggle.setOnClickListener(v -> {
                satisfiedExpanded = !satisfiedExpanded;
                satisfiedList.setVisibility(satisfiedExpanded ? View.VISIBLE : View.GONE);
                chevron.animate().rotation(satisfiedExpanded ? 270 : 90).setDuration(150).start();
            });
            list.addView(toggle, Ui.fill());
            list.addView(satisfiedList, Ui.fill());
        }
        readinessCard.addView(list, ui.top(Ui.fill(), 8));
    }

    /** 卡片头部：图标 + 小标签/标题/说明 + 右侧状态胶囊。 */
    private LinearLayout header(int icon, int badgeBg, int badgeFg, String label, String title, TextView subtitle, TextView pill) {
        LinearLayout row = ui.row();
        row.setGravity(Gravity.TOP);
        row.addView(ui.badge(icon, badgeBg, badgeFg));
        LinearLayout texts = ui.column();
        TextView labelView = ui.label(label);
        labelView.setTextColor(ui.palette.textTertiary);
        texts.addView(labelView);
        texts.addView(Ui.singleLine(ui.text(title, 19, ui.palette.text, true)), ui.top(Ui.fill(), 5));
        texts.addView(Ui.singleLine(subtitle), ui.top(Ui.fill(), 5));
        row.addView(texts, ui.start(Ui.weight(), 14));
        if (pill != null) {
            row.addView(pill, ui.start(Ui.wrap(), 8));
        }
        return row;
    }

    private LinearLayout noticeRow(int icon, int color, int background, String text) {
        LinearLayout row = ui.row();
        row.setBackground(ui.pressable(background, 16));
        row.setPadding(ui.dp(14), ui.dp(12), ui.dp(14), ui.dp(12));
        row.setClickable(true);
        row.addView(ui.icon(icon, 20, color));
        TextView label = ui.text(text, 14, ui.palette.text, false);
        row.addView(label, ui.start(Ui.weight(), 12));
        row.addView(ui.icon(R.drawable.ic_chevron_right, 18, ui.palette.textTertiary));
        return row;
    }

    /** 每秒刷新：运行时长、链路延迟等不触发重建的文字。 */
    private void updateLiveTexts() {
        if (state == null) {
            return;
        }
        JSONObject link = state.optJSONObject("link");
        if (connectionDetails != null) connectionDetails.setMessage(connectionInfo(link));
        if (pcSubtitle != null && link != null) {
            String linkState = link.optString("state", "idle");
            JSONObject transport = link.optJSONObject("transport");
            if ("online".equals(linkState)) {
                String remote = transport != null ? transport.optString("remote") : "";
                if (pcLatency != null) pcLatency.setText(latency(link));
                ConnectionPresets.Item current = profile(link).find(link.optString("endpoint"));
                String route = current == null ? remote : current.usb() ? current.title()
                        : current.name.isEmpty() ? remote : current.title() + " · " + remote;
                pcSubtitle.setText(route);
            } else if (link.optBoolean("configured") || "timed_out".equals(linkState)) {
                pcSubtitle.setText(Format.linkDetail(link));
            } else {
                pcSubtitle.setText("手机与电脑需在同一局域网");
            }
        }
        JSONObject game = state.optJSONObject("game");
        if (gameSubtitle != null && game != null) {
            gameSubtitle.setText(describeGame(game));
        }
    }

    private static String describeGame(JSONObject game) {
        String phase = game.optString("phase", "none");
        String world = game.optString("world_name", "");
        long started = game.optLong("started_at");
        switch (phase) {
            case "launching": return "等待游戏进程启动";
            case "loading": return world.isEmpty() ? "引擎已启动" : world;
            case "reattaching": return "后台服务刚刚重启";
            case "in_world": return world + " · 已运行 " + Format.duration(System.currentTimeMillis() - started);
            default: {
                JSONObject exit = game.optJSONObject("exit");
                if (exit == null) {
                    return "游戏只在 AI 需要时运行";
                }
                return "上次" + Format.exitReason(exit) + " · " + Format.ago(exit.optLong("at"));
            }
        }
    }

    private static boolean isAbnormal(String reason) {
        return "died".equals(reason) || "lost".equals(reason) || "failed_to_start".equals(reason);
    }

    // ---- 操作 ----------------------------------------------------------------

    private void stopGame() {
        busy = true;
        gameKey = null;
        onState(state);
        client.call(service -> service.stopGame(), result -> {
            busy = false;
            gameKey = null;
            onState(state);
        });
    }

    private void confirmDisconnect() {
        new AlertDialog.Builder(this)
                .setTitle("取消配对？")
                .setMessage("断开后手机不再自动连接这台电脑，需要重新配对才能恢复。")
                .setNegativeButton("取消", null)
                .setPositiveButton("断开", (dialog, which) -> client.call(service -> {
                    service.disconnectPc();
                    return "{\"ok\":true}";
                }, null))
                .show();
    }

    /** 主操作扫码，旁边是输入配对码（模拟器等无法扫码时）。 */
    private LinearLayout scanActions(String label) {
        LinearLayout row = ui.row();
        TextView scan = ui.button(label, Ui.ButtonStyle.FILLED, v -> openScanner());
        android.graphics.drawable.Drawable icon = getDrawable(R.drawable.ic_scan);
        if (icon != null) {
            icon = icon.mutate();
            icon.setTint(ui.palette.onAccent);
            icon.setBounds(0, 0, ui.dp(20), ui.dp(20));
            scan.setCompoundDrawables(icon, null, null, null);
            scan.setCompoundDrawablePadding(ui.dp(8));
        }
        row.addView(scan);
        row.addView(ui.button("输入配对码", Ui.ButtonStyle.TEXT, v -> openPairing(null, true, false)), ui.start(Ui.wrap(), 8));
        return row;
    }

    private void openScanner() {
        startActivityForResult(new Intent(this, ScannerActivity.class), REQUEST_SCAN);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQUEST_SCAN) {
            return;
        }
        if (resultCode == RESULT_OK && data != null) {
            openPairing(data.getStringExtra(ScannerActivity.EXTRA_RESULT), false, false);
        } else if (resultCode == ScannerActivity.RESULT_MANUAL) {
            openPairing(null, true, false);
        }
    }

    /** 连接页负责连接过程与结果展示（扫码结果在那里直接连接）。 */
    private void openPairing(String pairingUri, boolean manual, boolean external) {
        startActivity(new Intent(this, OnboardingActivity.class)
                .putExtra(OnboardingActivity.EXTRA_STEP, OnboardingActivity.STEP_CONNECT)
                .putExtra(OnboardingActivity.EXTRA_PAIRING_URI, pairingUri)
                .putExtra(OnboardingActivity.EXTRA_PAIRING_EXTERNAL, external)
                .putExtra(OnboardingActivity.EXTRA_MANUAL, manual));
    }

    private void showError(String title, JSONObject result) {
        JSONObject error = result.optJSONObject("error");
        new AlertDialog.Builder(this)
                .setTitle(title)
                .setMessage(error != null ? error.optString("message") : "未知错误")
                .setPositiveButton("知道了", null)
                .show();
    }
}
