package dev.netherlink.app;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.text.Editable;
import android.text.InputFilter;
import android.text.InputType;
import android.text.TextWatcher;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;

import dev.netherlink.R;
import dev.netherlink.agent.Readiness;
import dev.netherlink.app.scan.PairingUri;
import dev.netherlink.app.scan.PcFinder;
import dev.netherlink.app.scan.ScannerActivity;
import dev.netherlink.app.ui.Palette;
import dev.netherlink.app.ui.Ui;

/**
 * 首次向导（design.md §6.1）：把"一次性准备"集中走完 —— 确认 dev 版、允许后台运行、连接电脑。
 * 之后每个会话都不需要人。也可以从主页单独进入某一步（EXTRA_STEP），走完即返回。
 */
public final class OnboardingActivity extends NlActivity implements AgentClient.Observer {
    static final String EXTRA_STEP = "step";
    /** 从主页扫码后进入：直接用这个配对 URI 连接。 */
    static final String EXTRA_PAIRING_URI = "pairing_uri";
    /** 从扫码页或主页选择"输入配对码"后进入：展开配对码。 */
    static final String EXTRA_MANUAL = "manual";
    /** 配对请求来自应用外部（电脑经 adb 发来的 USB 配对）：连接前先请用户确认 */
    static final String EXTRA_PAIRING_EXTERNAL = "pairing_external";
    private static final int REQUEST_SCAN = 10;
    static final int STEP_RUNTIME = 0;
    static final int STEP_BACKGROUND = 1;
    static final int STEP_CONNECT = 2;
    private static final int STEPS = 3;
    private static final String[] BACKGROUND_ITEMS = {
            Readiness.OVERLAY, Readiness.BATTERY, Readiness.NOTIFICATIONS};

    private Ui ui;
    private AgentClient client;
    private JSONObject state;
    private int step;
    private boolean single;

    private LinearLayout progress;
    private TextView stepCaption;
    private TextView title;
    private TextView description;
    private LinearLayout content;
    private LinearLayout dynamic;
    private TextView primary;
    private TextView secondary;
    private String dynamicKey;
    private boolean busy;
    private String error;

    private View codeForm;
    private View scanCard;
    private LinearLayout codeBody;
    private boolean codeExpanded;
    private PairingUri pendingPairing;
    private boolean pendingExternal;
    private EditText codeInput;
    private EditText addressInput;
    private TextView findStatus;
    private LinearLayout foundRow;
    private PcFinder finder;
    /** 用户自己改过地址后，查找结果不再覆盖它。 */
    private boolean addressEdited;
    /** 最近一次连接用的是 "code"（配对码）还是 "scan"（二维码），决定被拒绝时的提示。 */
    private String lastAttempt;
    private String rejectedFor;
    // 填满 6 位已自动提交；Binder 返回只表示开始拨号，不能立刻再提交同一次配对。
    private boolean codePending;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        ui = new Ui(this, Palette.of(this));
        Screens.applyWindow(this, ui.palette);
        single = getIntent().hasExtra(EXTRA_STEP);
        step = saved != null ? saved.getInt(EXTRA_STEP) : getIntent().getIntExtra(EXTRA_STEP, STEP_RUNTIME);
        // 模拟器没法扫自己电脑的屏幕：默认展开配对码
        codeExpanded = getIntent().getBooleanExtra(EXTRA_MANUAL, false) || PcFinder.isEmulator();
        finder = new PcFinder(this);
        pendingPairing = PairingUri.parse(getIntent().getStringExtra(EXTRA_PAIRING_URI));
        pendingExternal = pendingPairing != null && getIntent().getBooleanExtra(EXTRA_PAIRING_EXTERNAL, false);
        setContentView(buildLayout());
        client = new AgentClient(this, this);
        enterStep(step);
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putInt(EXTRA_STEP, step);
    }

    @Override
    protected void onStart() {
        super.onStart();
        client.connect();
    }

    @Override
    protected void onStop() {
        client.disconnect();
        finder.cancel();
        super.onStop();
    }

    @Override
    protected void onRestart() {
        super.onRestart();
        if (codeBody != null && codeExpanded && !addressEdited) {
            startFinding();
        }
    }

    @Override
    public void onBackPressed() {
        if (!single && step > STEP_RUNTIME) {
            enterStep(step - 1);
        } else {
            super.onBackPressed();
        }
    }

    // ---- 布局 ----------------------------------------------------------------

    private View buildLayout() {
        LinearLayout root = ui.column();
        root.setBackgroundColor(ui.palette.background);

        LinearLayout top = ui.column();
        top.setPadding(ui.dp(24), ui.dp(20), ui.dp(24), 0);
        progress = ui.row();
        top.addView(progress, Ui.fill());
        stepCaption = ui.label("");
        stepCaption.setTextColor(ui.palette.textTertiary);
        top.addView(stepCaption, ui.top(Ui.fill(), 14));
        root.addView(top, Ui.fill());

        ScrollView scroll = new ScrollView(this);
        LinearLayout body = ui.column();
        body.setPadding(ui.dp(24), ui.dp(8), ui.dp(24), ui.dp(24));
        body.setClipToPadding(false); // 卡片阴影会超出内容区，不能按内边距裁剪
        title = ui.text("", 28, ui.palette.text, true);
        description = ui.body("");
        description.setLineSpacing(0, 1.3f);
        content = ui.column();
        body.addView(title, Ui.fill());
        body.addView(description, ui.top(Ui.fill(), 12));
        body.addView(content, ui.top(Ui.fill(), 24));
        scroll.addView(body);
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout bottom = ui.row();
        bottom.setPadding(ui.dp(16), ui.dp(12), ui.dp(24), ui.dp(20));
        secondary = ui.button("", Ui.ButtonStyle.TEXT, v -> onSecondary());
        bottom.addView(secondary);
        bottom.addView(new View(this), new LinearLayout.LayoutParams(0, 0, 1f)); // 占位：高度必须为 0，普通 View 在 wrap_content 下会占满可用高度
        primary = ui.button("", Ui.ButtonStyle.FILLED, v -> onPrimary());
        bottom.addView(primary);
        root.addView(bottom, Ui.fill());
        return root;
    }

    private void renderProgress() {
        progress.removeAllViews();
        for (int index = 0; index < STEPS; index++) {
            View segment = new View(this);
            boolean reached = index <= step;
            segment.setBackground(ui.rounded(reached ? ui.palette.accent : ui.palette.outline, 4));
            LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(0, ui.dp(4), 1f);
            if (index > 0) {
                params.setMarginStart(ui.dp(6));
            }
            progress.addView(segment, params);
        }
        stepCaption.setText("第 " + (step + 1) + " 步，共 " + STEPS + " 步");
    }

    private void enterStep(int next) {
        step = next;
        error = null;
        dynamicKey = null;
        renderProgress();
        content.removeAllViews();
        dynamic = ui.column();
        finder.cancel();
        codeInput = null;
        addressInput = null;
        findStatus = null;
        foundRow = null;
        codeForm = null;
        scanCard = null;
        codeBody = null;
        switch (step) {
            case STEP_RUNTIME:
                title.setText("准备游戏运行时");
                description.setText("NetherLink 直接使用手机上已安装的我的世界测试版（dev 版），不下载也不复制游戏。请确认使用下面这个版本。");
                content.addView(dynamic, Ui.fill());
                break;
            case STEP_BACKGROUND:
                title.setText("保持在后台运行");
                description.setText("NetherLink 需要一直在后台保持与电脑的连接，并能随时启动游戏。下面这些设置只需要做一次。");
                content.addView(dynamic, Ui.fill());
                break;
            default:
                title.setText("连接电脑");
                description.setText("在电脑上让 AI 运行 nlk pair，电脑会弹出配对窗口。扫描窗口里的二维码，或输入窗口下方的 6 位配对码。配对后手机会记住这台电脑，之后自动连接。");
                content.addView(dynamic, Ui.fill());
                scanCard = buildScanCard();
                codeForm = buildCodeForm();
                if (PcFinder.isEmulator()) {
                    content.addView(codeForm, ui.top(Ui.fill(), 12));
                    content.addView(scanCard, ui.top(Ui.fill(), 12));
                } else {
                    content.addView(scanCard, ui.top(Ui.fill(), 12));
                    content.addView(codeForm, ui.top(Ui.fill(), 12));
                }
                if (codeExpanded) {
                    startFinding();
                }
                break;
        }
        render();
        startPendingPairing();
    }

    /** 扫码结果或电脑经 USB 发来的配对请求：到了"连接电脑"一步、后台服务也连上了才处理。 */
    private void startPendingPairing() {
        if (pendingPairing == null || step != STEP_CONNECT || state == null) {
            return;
        }
        PairingUri pairing = pendingPairing;
        pendingPairing = null;
        if (pendingExternal) {
            pendingExternal = false;
            confirmExternalPairing(pairing);
        } else {
            connectPairing(pairing);
        }
    }

    // ---- 渲染 ----------------------------------------------------------------

    @Override
    public void onUnavailable(String message) {
        error = message;
        dynamicKey = null;
        render();
    }

    @Override
    public void onState(JSONObject next) {
        state = next;
        JSONObject link = next.optJSONObject("link");
        String status = link != null ? link.optString("state") : "";
        if ("online".equals(status) || "timed_out".equals(status) || "rejected".equals(status)) {
            codePending = false;
        }
        render();
        startPendingPairing();
    }

    private void render() {
        switch (step) {
            case STEP_RUNTIME:
                renderRuntime();
                break;
            case STEP_BACKGROUND:
                renderBackground();
                break;
            default:
                renderConnect();
                break;
        }
    }

    private void renderRuntime() {
        JSONObject runtime = state != null ? state.optJSONObject("runtime") : null;
        String key = (runtime != null ? runtime.toString() : "") + busy + error;
        if (key.equals(dynamicKey)) {
            return;
        }
        dynamicKey = key;
        dynamic.removeAllViews();
        Palette p = ui.palette;
        if (runtime == null) {
            dynamic.addView(loadingRow("正在检测…"));
            setPrimary("确认使用", false);
            setSecondary(single ? "取消" : null);
            return;
        }
        LinearLayout card = ui.card();
        if (!runtime.optBoolean("installed")) {
            card.addView(cardHeader(R.drawable.ic_alert, p.warningContainer, p.warning, "没有找到 dev 版", "请先安装我的世界测试版（com.netease.mctest）"));
            dynamic.addView(card, Ui.fill());
            setPrimary("确认使用", false);
            setSecondary(single ? "取消" : null);
            return;
        }
        boolean verified = runtime.optBoolean("verified");
        boolean usable = runtime.optBoolean("usable");
        boolean confirmed = runtime.optBoolean("confirmed");
        card.addView(cardHeader(R.drawable.ic_cube, verified ? p.accentContainer : p.warningContainer,
                verified ? p.onAccentContainer : p.warning, "我的世界测试版", runtime.optString("package")));
        card.addView(ui.divider(), ui.top(Ui.fill(), 18));
        card.addView(detailRow("版本", runtime.optString("version"),
                verified ? ui.pill("已验证", p.successContainer, p.success) : ui.pill("未验证", p.warningContainer, p.warning)));
        card.addView(detailRow("签名", shortSigner(runtime.optString("signer")), null));
        card.addView(detailRow("引擎库", runtime.optBoolean("engine_present") ? "已就绪" : "缺失", null));
        dynamic.addView(card, Ui.fill());
        if (!verified && usable) {
            // 未验证的版本：说清楚验证过哪个版本、可能出什么问题，由用户决定
            JSONArray versions = runtime.optJSONArray("verified_versions");
            StringBuilder list = new StringBuilder();
            for (int index = 0; versions != null && index < versions.length(); index++) {
                list.append(index == 0 ? "" : "、").append(versions.optString(index)).append(".x");
            }
            TextView warning = ui.caption("NetherLink 已在 " + list + " 上验证。当前版本 " + runtime.optString("version")
                    + " 未经验证：引擎接口在版本之间通常不变，但可能出现启动失败、进不了世界或部分功能异常。"
                    + "确认后可以继续使用；遇到问题请反馈游戏版本号。");
            warning.setTextColor(p.warning);
            dynamic.addView(warning, ui.top(Ui.fill(), 12));
        }
        if (!usable) {
            TextView missing = ui.caption("这个 dev 版缺少引擎库 libminecraftpe.so（需要 arm64 版本），无法使用。");
            missing.setTextColor(p.warning);
            dynamic.addView(missing, ui.top(Ui.fill(), 12));
        }
        TextView note = ui.caption(confirmed ? "已确认。dev 版更新或签名变化后会请你重新确认。"
                : "确认后，只有这个版本和签名会被使用；版本或签名变化时会请你重新确认。");
        note.setTextColor(p.textTertiary);
        dynamic.addView(note, ui.top(Ui.fill(), 12));
        addError();
        if (!usable) {
            setPrimary("确认使用", false);
        } else {
            setPrimary(confirmed ? "继续" : verified ? "确认使用" : "仍然使用此版本", !busy);
        }
        setSecondary(single ? "取消" : null);
    }

    private void renderBackground() {
        JSONArray readiness = state != null ? state.optJSONArray("readiness") : null;
        String key = (readiness != null ? readiness.toString() : "");
        if (key.equals(dynamicKey)) {
            return;
        }
        dynamicKey = key;
        dynamic.removeAllViews();
        Palette p = ui.palette;
        if (readiness == null) {
            dynamic.addView(loadingRow("正在检查…"));
            setPrimary("继续", false);
            return;
        }
        LinearLayout card = ui.card();
        card.setPadding(ui.dp(16), ui.dp(8), ui.dp(16), ui.dp(8));
        boolean requiredMissing = false;
        for (String id : BACKGROUND_ITEMS) {
            JSONObject item = find(readiness, id);
            if (item == null) {
                continue;
            }
            boolean ok = "ok".equals(item.optString("state"));
            requiredMissing |= !ok && item.optBoolean("required");
            ReadinessUi presentation = ReadinessUi.of(id);
            View trailing = ok ? ui.icon(R.drawable.ic_check_circle, 24, p.success)
                    : ui.button("去设置", Ui.ButtonStyle.TONAL, v -> ReadinessUi.fix(this, id));
            if (!ok) {
                ((TextView) trailing).setMinHeight(ui.dp(40));
                ((TextView) trailing).setTextSize(14);
                trailing.setPadding(ui.dp(16), 0, ui.dp(16), 0);
            }
            card.addView(ui.listRow(presentation.icon, ok ? p.success : p.textSecondary, presentation.title,
                    presentation.describe(item.optString("state")), trailing, null), Ui.fill());
        }
        dynamic.addView(card, Ui.fill());
        TextView note = ui.caption("设置完成后返回这里即可，状态会自动更新。");
        note.setTextColor(p.textTertiary);
        dynamic.addView(note, ui.top(Ui.fill(), 12));
        setPrimary("继续", true);
        setSecondary(requiredMissing && !single ? "稍后处理" : (single ? "返回" : null));
    }

    private void renderConnect() {
        JSONObject link = state != null ? state.optJSONObject("link") : null;
        String linkState = link != null ? link.optString("state", "idle") : "idle";
        JSONObject pc = link != null ? link.optJSONObject("pc") : null;
        boolean configured = link != null && link.optBoolean("configured");
        JSONObject lastError = link != null ? link.optJSONObject("last_error") : null;
        String key = linkState + configured + (pc != null ? pc.optString("name") : "") + busy + error
                + (lastError != null ? lastError.optString("code") : "") + lastAttempt
                + (link != null ? "|" + link.optInt("attempts") + "|" + link.optString("endpoint") : "");
        if (key.equals(dynamicKey)) {
            return;
        }
        dynamicKey = key;
        dynamic.removeAllViews();
        Palette p = ui.palette;
        boolean online = "online".equals(linkState);
        LinearLayout card = null;
        if (online) {
            card = ui.card();
            card.addView(cardHeader(R.drawable.ic_check_circle, p.successContainer, p.success,
                    "已连接 " + (pc != null ? pc.optString("name", "电脑") : "电脑"), "手机会自动保持连接，电脑上的 AI 现在可以驱动游戏了"));
        } else if (busy) {
            card = ui.card();
            card.addView(cardHeader(R.drawable.ic_computer, p.accentContainer, p.onAccentContainer, "正在准备连接", "正在检查电脑地址"));
        } else if ("timed_out".equals(linkState)) {
            card = ui.card();
            card.addView(cardHeader(R.drawable.ic_alert, p.dangerContainer, p.danger, Format.linkTitle(linkState), Format.linkDetail(link)));
        } else if ("rejected".equals(linkState) && lastAttempt != null) {
            // 只提示本页发起的配对结果；进入本页前旧链路就被拒绝的状态在主页已经说明，这里再显示会误以为输错了
            card = ui.card();
            if ("code".equals(lastAttempt)) {
                card.addView(cardHeader(R.drawable.ic_alert, p.dangerContainer, p.danger, "配对码不正确或已过期",
                        "请核对电脑配对窗口里的 6 位数字。窗口关闭或连续输错 5 次后，需要在电脑上重新发起配对"));
                // 每次被拒绝只清空一次，方便直接重输
                if (codeInput != null && !"code".equals(rejectedFor)) {
                    codeInput.setText("");
                    codeInput.requestFocus();
                }
            } else {
                card.addView(cardHeader(R.drawable.ic_alert, p.dangerContainer, p.danger, "电脑没有接受这部手机",
                        "配对窗口可能已经过期，请在电脑上重新发起配对后再扫码或输入配对码"));
            }
            rejectedFor = lastAttempt;
        } else if (configured && !"rejected".equals(linkState)) {
            card = ui.card();
            LinearLayout row = cardHeader(R.drawable.ic_computer, p.accentContainer, p.onAccentContainer,
                    Format.linkTitle(linkState), Format.linkDetail(link));
            if (!"backoff".equals(linkState)) {
                row.addView(ui.spinner(24, p.accent), ui.start(new LinearLayout.LayoutParams(ui.dp(24), ui.dp(24)), 8));
            }
            card.addView(row);
        }
        if (card != null) {
            dynamic.addView(card, Ui.fill());
        }
        addError();
        if (!"rejected".equals(linkState)) {
            rejectedFor = null;
        }
        if (online) {
            setPrimary("完成", true);
            setSecondary(null);
            finder.cancel();
        } else {
            setSecondary(single ? "返回" : "稍后再连接");
        }
        updateConnectPrimary();
        // 已连上就不需要扫码或输入配对码
        if (scanCard != null) {
            scanCard.setVisibility(online ? View.GONE : View.VISIBLE);
        }
        if (codeForm != null) {
            codeForm.setVisibility(online ? View.GONE : View.VISIBLE);
        }
    }

    private boolean linkOnline() {
        JSONObject link = state != null ? state.optJSONObject("link") : null;
        return link != null && "online".equals(link.optString("state"));
    }

    /** 底部主按钮：展开配对码时是"配对"（填满 6 位才可用），否则是"扫码连接"。 */
    private void updateConnectPrimary() {
        if (step != STEP_CONNECT || linkOnline()) {
            return;
        }
        if (codeExpanded && codeInput != null) {
            setPrimary(codePending ? "配对中" : "配对", !busy && !codePending && codeReady());
        } else {
            setPrimary("扫码连接", !busy);
        }
    }

    private boolean codeReady() {
        return codeInput != null && codeInput.length() == 6 && addressInput != null
                && addressInput.getText().toString().trim().length() > 0;
    }

    /** 扫码入口：整张卡片可点，最显眼的连接方式。 */
    private View buildScanCard() {
        Palette p = ui.palette;
        LinearLayout card = ui.card();
        card.setBackground(ui.pressable(p.surface, 24));
        card.setClickable(true);
        card.setOnClickListener(v -> openScanner());
        LinearLayout row = ui.row();
        android.widget.FrameLayout badge = ui.badge(R.drawable.ic_scan, p.accent, p.onAccent);
        badge.setLayoutParams(new LinearLayout.LayoutParams(ui.dp(56), ui.dp(56)));
        badge.setBackground(ui.rounded(p.accent, 18));
        row.addView(badge);
        LinearLayout texts = ui.column();
        texts.addView(ui.text("扫码连接", 18, p.text, true));
        texts.addView(ui.caption("扫描电脑配对窗口里的二维码"), ui.top(Ui.fill(), 5));
        row.addView(texts, ui.start(Ui.weight(), 16));
        row.addView(ui.icon(R.drawable.ic_chevron_right, 22, p.textTertiary));
        card.addView(row);
        return card;
    }

    /** 配对码：电脑配对窗口下方的 6 位数字；地址自动查找，找不到时照窗口里显示的地址填写。 */
    private View buildCodeForm() {
        Palette p = ui.palette;
        LinearLayout card = ui.card();
        card.setPadding(ui.dp(20), ui.dp(8), ui.dp(20), ui.dp(8));
        LinearLayout header = ui.row();
        header.setPadding(0, ui.dp(10), 0, ui.dp(10));
        header.setBackground(ui.pressable(0, 14));
        header.setClickable(true);
        header.addView(ui.icon(R.drawable.ic_keyboard, 22, p.textSecondary));
        LinearLayout headerTexts = ui.column();
        headerTexts.addView(ui.text("输入配对码", 16, p.text, false));
        headerTexts.addView(ui.caption(PcFinder.isEmulator() ? "模拟器无法扫码时使用" : "无法扫码时使用"), ui.top(Ui.fill(), 2));
        header.addView(headerTexts, ui.start(Ui.weight(), 14));
        android.widget.ImageView chevron = ui.icon(R.drawable.ic_chevron_right, 20, p.textTertiary);
        chevron.setRotation(codeExpanded ? 270 : 90);
        header.addView(chevron);
        card.addView(header, Ui.fill());

        codeBody = ui.column();
        codeInput = input("······", InputType.TYPE_CLASS_NUMBER);
        codeInput.setFilters(new InputFilter[] {new InputFilter.LengthFilter(6)});
        codeInput.setTextSize(28);
        codeInput.setLetterSpacing(0.5f);
        codeInput.setGravity(Gravity.CENTER);
        codeInput.setTypeface(android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL));
        codeInput.setContentDescription("6 位配对码");
        codeBody.addView(codeInput, ui.top(Ui.fill(), 6));
        TextView codeHint = ui.caption("电脑配对窗口下方的 6 位数字，5 分钟内有效");
        codeHint.setTextColor(p.textTertiary);
        codeBody.addView(codeHint, ui.top(Ui.fill(), 8));

        LinearLayout addressHeader = ui.row();
        addressHeader.addView(ui.text("电脑地址", 14, p.textSecondary, true), Ui.weight());
        findStatus = ui.caption("");
        addressHeader.addView(findStatus, ui.start(Ui.wrap(), 8));
        codeBody.addView(addressHeader, ui.top(Ui.fill(), 18));
        addressInput = input("例如 192.168.1.10:47100", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        codeBody.addView(addressInput, ui.top(Ui.fill(), 8));
        foundRow = ui.row();
        foundRow.setVisibility(View.GONE);
        codeBody.addView(foundRow, ui.top(Ui.fill(), 8));
        codeBody.setPadding(0, 0, 0, ui.dp(12));
        codeBody.setVisibility(codeExpanded ? View.VISIBLE : View.GONE);
        card.addView(codeBody, Ui.fill());

        codeInput.addTextChangedListener(new SimpleWatcher(() -> {
            codePending = false;
            updateConnectPrimary();
            // 填满 6 位且已经有地址：直接配对，不必再点按钮
            if (codeInput.length() == 6 && codeReady() && !busy) {
                submitCode();
            }
        }));
        addressInput.addTextChangedListener(new SimpleWatcher(() -> {
            if (addressInput.hasFocus()) {
                addressEdited = true;
                codePending = false;
            }
            updateConnectPrimary();
        }));
        header.setOnClickListener(v -> {
            codeExpanded = !codeExpanded;
            codeBody.setVisibility(codeExpanded ? View.VISIBLE : View.GONE);
            chevron.animate().rotation(codeExpanded ? 270 : 90).setDuration(150).start();
            if (codeExpanded) {
                codeInput.requestFocus();
                if (!addressEdited && addressInput.length() == 0) {
                    startFinding();
                }
            }
            updateConnectPrimary();
        });
        return card;
    }

    /** 在局域网（以及模拟器的宿主机）上找开着配对端口的电脑，找到后自动填入地址。 */
    private void startFinding() {
        if (findStatus == null) {
            return;
        }
        findStatus.setText("正在查找电脑…");
        findStatus.setTextColor(ui.palette.textTertiary);
        foundRow.removeAllViews();
        foundRow.setVisibility(View.GONE);
        finder.start(lastHost(), new PcFinder.Listener() {
            private int count;

            @Override
            public void onFound(String address) {
                if (addressInput == null) {
                    return;
                }
                count++;
                if (count == 1 && !addressEdited) {
                    addressInput.setText(address);
                    updateConnectPrimary();
                }
                findStatus.setText(count == 1 ? "已找到电脑" : "找到 " + count + " 台电脑");
                findStatus.setTextColor(ui.palette.success);
                // 多台电脑时列出来，点一下切换
                TextView chip = ui.pill(address, ui.palette.surfaceHigh, ui.palette.text);
                chip.setClickable(true);
                chip.setOnClickListener(v -> {
                    addressInput.setText(address);
                    addressEdited = true;
                    updateConnectPrimary();
                });
                foundRow.addView(chip, foundRow.getChildCount() == 0 ? Ui.wrap() : ui.start(Ui.wrap(), 8));
                foundRow.setVisibility(count > 1 ? View.VISIBLE : View.GONE);
            }

            @Override
            public void onFinished(java.util.List<String> found) {
                if (findStatus != null && found.isEmpty()) {
                    findStatus.setText("没有自动找到，请照配对窗口里的地址填写");
                    findStatus.setTextColor(ui.palette.warning);
                }
            }
        });
    }

    /** 上次连接的电脑主机名或 IP，优先试它。 */
    private String lastHost() {
        JSONObject link = state != null ? state.optJSONObject("link") : null;
        String endpoint = link != null ? link.optString("endpoint", "") : "";
        String address = endpoint.replace("nl+tcp://", "");
        int colon = address.lastIndexOf(':');
        return colon > 0 ? address.substring(0, colon) : null;
    }

    private static final class SimpleWatcher implements TextWatcher {
        private final Runnable onChange;

        SimpleWatcher(Runnable onChange) {
            this.onChange = onChange;
        }

        @Override
        public void beforeTextChanged(CharSequence text, int start, int count, int after) {}

        @Override
        public void onTextChanged(CharSequence text, int start, int before, int count) {}

        @Override
        public void afterTextChanged(Editable text) {
            onChange.run();
        }
    }

    private EditText input(String hint, int type) {
        EditText edit = new EditText(this);
        edit.setHint(hint);
        edit.setInputType(type);
        edit.setSingleLine(true);
        edit.setTextSize(16);
        edit.setTextColor(ui.palette.text);
        edit.setHintTextColor(ui.palette.textTertiary);
        edit.setBackground(ui.rounded(ui.palette.surfaceHigh, 14));
        edit.setPadding(ui.dp(16), ui.dp(14), ui.dp(16), ui.dp(14));
        return edit;
    }

    // ---- 组件 ----------------------------------------------------------------

    private LinearLayout cardHeader(int icon, int bg, int fg, String titleText, String subtitle) {
        LinearLayout row = ui.row();
        row.addView(ui.badge(icon, bg, fg));
        LinearLayout texts = ui.column();
        texts.addView(ui.text(titleText, 17, ui.palette.text, true));
        TextView sub = ui.caption(subtitle);
        texts.addView(sub, ui.top(Ui.fill(), 5));
        row.addView(texts, ui.start(Ui.weight(), 14));
        return row;
    }

    private LinearLayout detailRow(String label, String value, View trailing) {
        LinearLayout row = ui.row();
        row.setPadding(0, ui.dp(14), 0, 0);
        TextView labelView = ui.text(label, 15, ui.palette.textSecondary, false);
        row.addView(labelView, new LinearLayout.LayoutParams(ui.dp(72), ViewGroup.LayoutParams.WRAP_CONTENT));
        TextView valueView = ui.text(value, 15, ui.palette.text, false);
        row.addView(valueView, Ui.weight());
        if (trailing != null) {
            row.addView(trailing, ui.start(Ui.wrap(), 8));
        }
        return row;
    }

    private LinearLayout loadingRow(String text) {
        LinearLayout row = ui.row();
        row.setPadding(ui.dp(4), ui.dp(8), 0, ui.dp(8));
        row.addView(ui.spinner(20, ui.palette.accent), new LinearLayout.LayoutParams(ui.dp(20), ui.dp(20)));
        row.addView(ui.body(text), ui.start(Ui.wrap(), 12));
        return row;
    }

    private void addError() {
        if (error == null) {
            return;
        }
        LinearLayout banner = ui.row();
        banner.setBackground(ui.rounded(ui.palette.dangerContainer, 16));
        banner.setPadding(ui.dp(14), ui.dp(12), ui.dp(14), ui.dp(12));
        banner.addView(ui.icon(R.drawable.ic_alert, 20, ui.palette.danger));
        TextView text = ui.text(error, 14, ui.palette.text, false);
        banner.addView(text, ui.start(Ui.weight(), 12));
        dynamic.addView(banner, ui.top(Ui.fill(), 12));
    }

    private void setPrimary(String text, boolean enabled) {
        primary.setText(text);
        ui.setEnabled(primary, enabled);
    }

    private void setSecondary(String text) {
        secondary.setVisibility(text == null ? View.INVISIBLE : View.VISIBLE);
        if (text != null) {
            secondary.setText(text);
        }
    }

    private static JSONObject find(JSONArray items, String id) {
        for (int index = 0; index < items.length(); index++) {
            JSONObject item = items.optJSONObject(index);
            if (item != null && id.equals(item.optString("id"))) {
                return item;
            }
        }
        return null;
    }

    private static String shortSigner(String signer) {
        if (signer == null || signer.length() < 16) {
            return String.valueOf(signer);
        }
        String head = signer.substring(0, 16).toUpperCase();
        return head.substring(0, 4) + " " + head.substring(4, 8) + " " + head.substring(8, 12) + " " + head.substring(12, 16) + " …";
    }

    // ---- 操作 ----------------------------------------------------------------

    private void onPrimary() {
        switch (step) {
            case STEP_RUNTIME: {
                JSONObject runtime = state != null ? state.optJSONObject("runtime") : null;
                if (runtime != null && runtime.optBoolean("confirmed")) {
                    advance();
                    return;
                }
                busy = true;
                error = null;
                render();
                client.call(service -> service.confirmRuntime(), result -> {
                    busy = false;
                    if (result.optBoolean("ok")) {
                        advance();
                    } else {
                        JSONObject failure = result.optJSONObject("error");
                        error = failure != null ? failure.optString("message") : "确认失败";
                        dynamicKey = null;
                        render();
                    }
                });
                return;
            }
            case STEP_BACKGROUND:
                advance();
                return;
            default: {
                JSONObject link = state != null ? state.optJSONObject("link") : null;
                if (link != null && "online".equals(link.optString("state"))) {
                    finishOnboarding();
                    return;
                }
                if (codeExpanded && codeInput != null) {
                    submitCode();
                } else {
                    openScanner();
                }
            }
        }
    }

    private void onSecondary() {
        if (single) {
            finish();
        } else if (step == STEP_CONNECT) {
            finishOnboarding();
        } else {
            advance();
        }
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
            PairingUri pairing = PairingUri.parse(data.getStringExtra(ScannerActivity.EXTRA_RESULT));
            if (pairing == null) {
                return;
            }
            if (state != null) {
                connectPairing(pairing);
            } else {
                pendingPairing = pairing; // 后台服务尚未连上：拿到第一份状态后再连接
            }
        } else if (resultCode == ScannerActivity.RESULT_MANUAL && codeBody != null && !codeExpanded) {
            codeExpanded = true;
            codeBody.setVisibility(View.VISIBLE);
            codeInput.requestFocus();
            if (!addressEdited && addressInput.length() == 0) {
                startFinding();
            }
            updateConnectPrimary();
        }
    }

    /**
     * 电脑经 adb 发来的配对请求（nlk pair --usb）。任何应用都能发这样的意图，所以必须由用户确认：
     * 确认后这台电脑可以在游戏里执行代码。
     */
    private void confirmExternalPairing(PairingUri pairing) {
        String pc = pairing.pcName != null && !pairing.pcName.isEmpty() ? "电脑「" + pairing.pcName + "」" : "一台电脑";
        new android.app.AlertDialog.Builder(this)
                .setTitle(pairing.viaUsb() ? "通过 USB 连接电脑？" : "连接电脑？")
                .setMessage(pc + "请求与这台手机配对" + (pairing.viaUsb() ? "（经 USB 数据线）" : "") + "。\n\n"
                        + "确认后，这台电脑可以启动游戏、同步 Mod 并在游戏里执行代码。只在你自己发起配对时确认。")
                .setPositiveButton("确认连接", (dialog, which) -> connectPairing(pairing))
                .setNegativeButton("取消", null)
                .setCancelable(true)
                .show();
    }

    /**
     * 配对窗口的二维码：用最先连通的局域网端点与一次性令牌配对（Noise 配对落地后改为完整的配对握手）。
     * 原生链路会先试本机回环端点（USB 路线，见 AgentController.withUsbFirst），所以 USB 配对时走数据线，
     * 同时保存一个局域网端点，拔线后还能连上。
     */
    private void connectPairing(PairingUri pairing) {
        codePending = false;
        busy = true;
        error = null;
        lastAttempt = "scan";
        dynamicKey = null;
        render();
        client.call(service -> {
            // 预探测仅决定顺序。TCP 可达不代表握手成功，配对期间保留其他网卡作为候选。
            java.util.List<String> chosen = new java.util.ArrayList<>();
            for (String endpoint : pairing.endpoints) {
                if (PairingUri.isLoopback(endpoint)) {
                    chosen.add(endpoint);
                }
            }
            java.util.List<String> lan = pairing.lanEndpoints();
            if (!PcFinder.isEmulator() && lan.size() > 1) {
                lan.removeIf(endpoint -> endpoint.startsWith("nl+tcp://10.0.2.2:"));
            }
            if (!lan.isEmpty()) {
                String first = PcFinder.firstReachable(lan);
                chosen.add(first);
                lan.remove(first);
                chosen.addAll(lan);
            }
            return service.pairPc(String.join(",", chosen), pairing.token);
        }, result -> {
            busy = false;
            if (!result.optBoolean("ok")) {
                JSONObject failure = result.optJSONObject("error");
                error = failure != null ? failure.optString("message") : "无法连接";
            }
            dynamicKey = null;
            render();
        });
    }

    private void submitCode() {
        if (busy || codePending || codeInput == null) {
            return;
        }
        String code = codeInput.getText().toString().trim();
        String address = addressInput.getText().toString().trim();
        if (!code.matches("\\d{6}")) {
            error = "请输入电脑配对窗口里的 6 位配对码";
            dynamicKey = null;
            render();
            return;
        }
        if (address.isEmpty()) {
            error = "请填写电脑地址（配对窗口里显示，例如 192.168.1.10:47100）";
            dynamicKey = null;
            render();
            return;
        }
        if (address.startsWith("nl+tcp://")) {
            address = address.substring("nl+tcp://".length());
        }
        if (address.lastIndexOf(':') <= address.lastIndexOf(']')) {
            address = address + ":" + PcFinder.DEFAULT_PORT; // 没写端口时用默认端口
        }
        String endpoint = "nl+tcp://" + address;
        finder.cancel();
        busy = true;
        error = null;
        lastAttempt = "code";
        codePending = true;
        rejectedFor = null;
        dynamicKey = null;
        render();
        client.call(service -> service.pairPc(endpoint, code), result -> {
            busy = false;
            if (!result.optBoolean("ok")) {
                codePending = false;
                JSONObject failure = result.optJSONObject("error");
                error = failure != null ? failure.optString("message") : "无法连接";
            }
            dynamicKey = null;
            render();
        });
    }

    private void advance() {
        if (single) {
            finish();
            return;
        }
        if (step + 1 < STEPS) {
            enterStep(step + 1);
        } else {
            finishOnboarding();
        }
    }

    private void finishOnboarding() {
        Onboarding.markDone(this);
        if (!single) {
            startActivity(new Intent(this, LauncherActivity.class));
        }
        finish();
    }
}
