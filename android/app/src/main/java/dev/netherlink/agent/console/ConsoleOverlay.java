package dev.netherlink.agent.console;

import android.animation.ValueAnimator;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.provider.Settings;
import android.text.Editable;
import android.text.InputType;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.TextUtils;
import android.text.TextWatcher;
import android.text.style.ForegroundColorSpan;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.AbsListView;
import android.widget.BaseAdapter;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.PopupMenu;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;

import dev.netherlink.R;
import dev.netherlink.agent.NativeAgent;

/**
 * 手机端悬浮控制台（用户调试路线，design.md §16.3），运行在 :agent 进程，由 AgentService 持有。
 *
 * - 收起态：可拖动的小圆钮，松手贴边；显示与游戏的连接状态和未读错误数；只占自己那一小块，不拦截游戏的触摸。
 * - 展开态：小面板，按住标题栏拖动、拖右下角调整大小（横竖屏各记一份），可调透明度；
 *   "日志"页按级别筛选、搜索、暂停跟随；"执行"页上面写代码、下面直接显示这次执行的输出。
 * - 焦点：只有点了输入框才让窗口获取输入焦点，返回键即交还给游戏。
 *
 * 日志经 NativeAgent.safaiaLogs 按序号增量拉取（后台线程，每 250ms）；执行经 Safaia 的 run_client / run_server。
 * 公开方法可在任何线程调用，界面操作都在主线程。
 */
public final class ConsoleOverlay {
    private static final String TAG = "NetherLink";
    private static final long POLL_MS = 250;
    /** 日志按块回收：超过上限时一次删掉最旧的一块（上限的 1/5），而不是每来一行删一行。 */
    private static final int MAX_ENTRIES = 3000;
    private static final int TRIM_ENTRIES = MAX_ENTRIES / 5;
    private static final int MAX_OUTPUT = 600;
    private static final int TRIM_OUTPUT = MAX_OUTPUT / 5;
    private static final int MAX_HISTORY = 20;
    /** 单条日志在界面上最多显示的字符数；全文仍可长按复制。超长行的测量与绘制很慢。 */
    private static final int MAX_DISPLAY_CHARS = 4000;

    // 悬浮在游戏之上，固定使用深色
    private static final int BG = 0xF2141518;
    private static final int SURFACE = 0xFF1E2126;
    private static final int SURFACE_HIGH = 0xFF2D3138;
    private static final int TEXT = 0xFFE3E3E3;
    private static final int TEXT_SECONDARY = 0xFF9AA0A6;
    private static final int TEXT_TERTIARY = 0xFF6F7378;
    private static final int ACCENT = 0xFF8AB4F8;
    private static final int ON_ACCENT = 0xFF0B1F3A;
    private static final int ERROR = 0xFFF28B82;
    private static final int ERROR_ROW = 0x29F28B82;
    private static final int WARNING = 0xFFFDD663;
    private static final int SUCCESS = 0xFF81C995;

    private static final int FILTER_ALL = 0;
    private static final int FILTER_ERROR = 1;
    private static final int FILTER_WARNING = 2;

    private final Context context;
    private final Runnable onClose;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final WindowManager windows;
    private final float density;
    private final SimpleDateFormat clock = new SimpleDateFormat("HH:mm:ss", Locale.ROOT);

    private HandlerThread pollThread;
    private Handler poller;
    private long cursor;
    private boolean enabled;

    // 模型（主线程）
    private final List<Entry> entries = new ArrayList<>();
    private final List<Entry> visible = new ArrayList<>();
    private final List<Entry> output = new ArrayList<>();
    private final List<String> history = new ArrayList<>();
    private long nextEntryId = 1;
    private long runStartId; // 本次执行之后到达的行进入"执行"页的输出区；0 表示还没执行过
    private int errorCount;
    private int warningCount;
    private int unreadErrors;
    private int filter = FILTER_ALL;
    private String query = "";
    private boolean autoScroll = true;
    private boolean connected;
    private String client;

    // 收起态
    private FrameLayout bubble;
    private WindowManager.LayoutParams bubbleParams;
    private View statusDot;
    private TextView badge;
    private boolean bubbleShown;

    // 展开态
    private PanelRoot panel;
    private WindowManager.LayoutParams panelParams;
    private boolean panelShown;
    private float panelAlpha = 1f;
    /** 用户拖动或调整过的位置与大小 {x, y, w, h}，横屏、竖屏各一份。 */
    private int[] landscapeFrame;
    private int[] portraitFrame;
    private View headerDot;
    private TextView statusText;
    private TextView logTab;
    private TextView runTab;
    private View logPage;
    private View runPage;
    private TextView[] filterChips;
    private ImageView pauseButton;
    private EditText searchInput;
    private TextView latestPill;
    private ListView logList;
    private TextView logEmpty;
    private LogAdapter logAdapter;
    private EditText codeInput;
    private TextView[] sideChips;
    private String side = "client";
    private TextView runHint;
    private ListView outputList;
    private TextView outputEmpty;
    private LogAdapter outputAdapter;

    public ConsoleOverlay(Context context, Runnable onClose) {
        this.context = context;
        this.onClose = onClose;
        this.windows = context.getSystemService(WindowManager.class);
        this.density = context.getResources().getDisplayMetrics().density;
    }

    /**
     * 屏幕旋转：Service 的 onConfigurationChanged 到来时窗口尺寸可能还没更新，
     * 所以另外监听显示器变化，等方向真的变了再重新摆放。
     */
    private final android.hardware.display.DisplayManager.DisplayListener displayListener =
            new android.hardware.display.DisplayManager.DisplayListener() {
                @Override
                public void onDisplayAdded(int displayId) {}

                @Override
                public void onDisplayRemoved(int displayId) {}

                @Override
                public void onDisplayChanged(int displayId) {
                    relayoutIfRotated();
                }
            };
    private Boolean lastLandscape;

    private void relayoutIfRotated() {
        boolean now = landscape();
        if (lastLandscape != null && lastLandscape == now) {
            return;
        }
        lastLandscape = now;
        if (bubbleShown) {
            snapBubble(false);
        }
        if (panelShown) {
            layoutPanel();
            windows.updateViewLayout(panel, panelParams);
        }
    }

    // ---- 公开接口（任何线程） ---------------------------------------------------

    public void setEnabled(boolean value) {
        main.post(() -> {
            if (enabled == value) {
                return;
            }
            enabled = value;
            android.hardware.display.DisplayManager displays = context.getSystemService(android.hardware.display.DisplayManager.class);
            if (value) {
                lastLandscape = landscape();
                displays.registerDisplayListener(displayListener, main);
                startPolling();
                syncWindows();
            } else {
                displays.unregisterDisplayListener(displayListener);
                stopPolling();
                hidePanel();
                hideBubble();
            }
        });
    }

    /** 屏幕旋转后重新布局：圆钮贴回边上，面板按新方向摆放。 */
    public void onConfigurationChanged() {
        main.postDelayed(this::relayoutIfRotated, 100);
    }

    public void destroy() {
        main.post(() -> {
            if (enabled) {
                context.getSystemService(android.hardware.display.DisplayManager.class).unregisterDisplayListener(displayListener);
            }
            enabled = false;
            stopPolling();
            hidePanel();
            hideBubble();
        });
    }

    // ---- 拉取日志 --------------------------------------------------------------

    private void startPolling() {
        if (pollThread != null) {
            return;
        }
        pollThread = new HandlerThread("console-logs");
        pollThread.start();
        poller = new Handler(pollThread.getLooper());
        Handler target = poller;
        target.post(new Runnable() {
            @Override
            public void run() {
                poll();
                target.postDelayed(this, POLL_MS);
            }
        });
    }

    private void stopPolling() {
        if (pollThread != null) {
            poller.removeCallbacksAndMessages(null);
            pollThread.quitSafely();
            pollThread = null;
            poller = null;
        }
    }

    /** 后台线程：增量取日志与连接状态，交给主线程。 */
    private void poll() {
        try {
            JSONObject logs = new JSONObject(NativeAgent.safaiaLogs(cursor, 500));
            cursor = logs.optLong("next", cursor);
            JSONArray lines = logs.optJSONArray("lines");
            JSONObject status = new JSONObject(NativeAgent.safaiaStatus());
            JSONArray sessions = status.optJSONArray("sessions");
            boolean ready = false;
            String name = null;
            for (int index = 0; sessions != null && index < sessions.length(); index++) {
                JSONObject session = sessions.optJSONObject(index);
                if (session != null && session.optBoolean("ready")) {
                    ready = true;
                    name = session.optString("client", null);
                }
            }
            final boolean isReady = ready;
            final String clientName = name;
            main.post(() -> {
                if (!enabled) {
                    return;
                }
                if (lines != null && lines.length() > 0) {
                    append(lines);
                }
                if (isReady != connected || (clientName != null && !clientName.equals(client))) {
                    connected = isReady;
                    client = clientName;
                    renderStatus();
                }
                syncWindows(); // 悬浮窗权限可能刚被授予
            });
        } catch (JSONException | RuntimeException error) {
            Log.w(TAG, "console poll failed", error);
        }
    }

    // ---- 模型 ------------------------------------------------------------------

    private static final class Entry {
        long id;
        long time;
        String level;
        StringBuilder text;
        boolean traceback;
        boolean open;
        boolean expanded;
        int lines = 1;
        /** 缓存：界面上显示的富文本与用于搜索的小写全文，内容变化时清空。 */
        CharSequence rendered;
        String lower;

        void invalidate() {
            rendered = null;
            lower = null;
        }

        String lower() {
            if (lower == null) {
                lower = text.toString().toLowerCase(Locale.ROOT);
            }
            return lower;
        }
    }

    private void append(JSONArray lines) {
        // 用户在看历史时，记下正在看的那一行，刷新后把它放回原处（头部的旧行会被删掉）
        long[] anchor = captureAnchor(logList, logAdapter);
        long[] outputAnchor = captureAnchor(outputList, outputAdapter);
        boolean changed = false;
        boolean outputChanged = false;
        for (int index = 0; index < lines.length(); index++) {
            JSONObject line = lines.optJSONObject(index);
            if (line == null) {
                continue;
            }
            String level = line.optString("level", "info");
            String text = line.optString("text");
            Entry last = entries.isEmpty() ? null : entries.get(entries.size() - 1);
            // traceback 合成一条，可以折叠
            if (last != null && last.traceback && last.open && "error".equals(level)) {
                last.text.append('\n').append(text);
                last.lines++;
                last.invalidate();
                if (!text.startsWith(" ") && !text.startsWith("\t")) {
                    last.open = false;
                }
                changed = true;
                outputChanged |= runStartId > 0 && last.id >= runStartId;
                continue;
            }
            Entry entry = new Entry();
            entry.id = nextEntryId++;
            entry.time = line.optLong("t");
            entry.level = level;
            entry.text = new StringBuilder(text);
            entry.traceback = "error".equals(level) && text.startsWith("Traceback");
            entry.open = entry.traceback;
            entries.add(entry);
            if (runStartId > 0 && entry.id >= runStartId) {
                output.add(entry);
                outputChanged = true;
            }
            if ("error".equals(level)) {
                errorCount++;
                if (!panelShown) {
                    unreadErrors++;
                }
            } else if ("warning".equals(level)) {
                warningCount++;
            }
            changed = true;
        }
        // 按块回收：超过上限才删，一次删到上限以下一整块。ArrayList 删头部要整体搬移，
        // 这样每 TRIM_ENTRIES 行才搬一次，而不是每次拉取都搬
        if (entries.size() > MAX_ENTRIES) {
            List<Entry> head = entries.subList(0, entries.size() - MAX_ENTRIES + TRIM_ENTRIES);
            for (Entry removed : head) {
                if ("error".equals(removed.level)) {
                    errorCount--;
                } else if ("warning".equals(removed.level)) {
                    warningCount--;
                }
            }
            head.clear();
        }
        if (output.size() > MAX_OUTPUT) {
            output.subList(0, output.size() - MAX_OUTPUT + TRIM_OUTPUT).clear();
        }
        if (changed) {
            refreshList(anchor);
            renderBadge();
        }
        if (outputChanged) {
            refreshOutput(outputAnchor);
        }
    }

    /** 列表不在底部时，返回 {第一行的 id, 它的顶部偏移}；在底部（跟随中）返回 null。 */
    private long[] captureAnchor(ListView list, LogAdapter adapter) {
        // 跟随中且在底部：交给 transcript 模式；暂停跟随时即使在底部也固定住当前行
        boolean following = list != logList || autoScroll;
        if (list == null || !panelShown || adapter.getCount() == 0 || (following && atBottom(list))) {
            return null;
        }
        int first = list.getFirstVisiblePosition();
        if (first >= adapter.getCount()) {
            return null;
        }
        View child = list.getChildAt(0);
        return new long[]{adapter.getItemId(first), child != null ? child.getTop() : 0};
    }

    /** 刷新后把记下的那一行放回原处；那一行已被删掉时放到最前面。 */
    private void restoreAnchor(ListView list, LogAdapter adapter, long[] anchor) {
        if (anchor == null) {
            return;
        }
        int index = adapter.indexOf(anchor[0]);
        list.setSelectionFromTop(Math.max(index, 0), index >= 0 ? (int) anchor[1] : 0);
    }

    private static boolean atBottom(ListView list) {
        int count = list.getCount();
        if (count == 0) {
            return true;
        }
        if (list.getLastVisiblePosition() < count - 1) {
            return false;
        }
        View last = list.getChildAt(list.getChildCount() - 1);
        return last == null || last.getBottom() <= list.getHeight() - list.getPaddingBottom() + 2;
    }

    private boolean matches(Entry entry) {
        if (filter == FILTER_ERROR && !"error".equals(entry.level)) {
            return false;
        }
        if (filter == FILTER_WARNING && !"warning".equals(entry.level)) {
            return false;
        }
        return query.isEmpty() || entry.lower().contains(query);
    }

    private void refreshList() {
        refreshList(null);
    }

    /**
     * 面板没显示时什么都不做（展开时再刷新）。不筛选时直接用全部日志，不复制列表；
     * 跟随最新由 ListView 的 transcript 模式负责：只有本来就在底部时才会滚到底，用户往上翻时不会被拽回去。
     */
    private void refreshList(long[] anchor) {
        if (panel == null || !panelShown) {
            return;
        }
        List<Entry> source;
        if (filter == FILTER_ALL && query.isEmpty()) {
            source = entries;
        } else {
            visible.clear();
            for (Entry entry : entries) {
                if (matches(entry)) {
                    visible.add(entry);
                }
            }
            source = visible;
        }
        logAdapter.setSource(source);
        restoreAnchor(logList, logAdapter, anchor);
        filterChips[FILTER_ERROR].setText(errorCount > 0 ? "错误 " + errorCount : "错误");
        filterChips[FILTER_WARNING].setText(warningCount > 0 ? "警告 " + warningCount : "警告");
        logEmpty.setText(entries.isEmpty()
                ? (connected ? "已连接游戏，暂时没有日志" : "等待游戏…\n在游戏里进入世界后自动连接")
                : "没有符合条件的日志");
    }

    private void refreshOutput() {
        refreshOutput(null);
    }

    private void refreshOutput(long[] anchor) {
        if (panel == null || !panelShown) {
            return;
        }
        outputAdapter.notifyDataSetChanged();
        restoreAnchor(outputList, outputAdapter, anchor);
        outputEmpty.setText(runStartId == 0 ? "执行结果会显示在这里" : "等待输出…");
    }

    // ---- 窗口 ------------------------------------------------------------------

    /** 按开关与权限决定显示什么：开启且有悬浮窗权限时，面板与圆钮二选一。 */
    private void syncWindows() {
        if (!enabled) {
            return;
        }
        if (!Settings.canDrawOverlays(context)) {
            hidePanel();
            hideBubble();
            return;
        }
        if (!panelShown && !bubbleShown) {
            showBubble();
        }
    }

    private int dp(float value) {
        return Math.round(value * density);
    }

    /**
     * 显示器当前（含旋转）的实际尺寸。不用 Service 上下文的 WindowMetrics：它跟着 Service 的配置走，
     * 旋转后不一定更新，会把竖屏尺寸用到横屏上。
     */
    @SuppressWarnings("deprecation")
    private Rect screen() {
        android.view.Display display = context.getSystemService(android.hardware.display.DisplayManager.class)
                .getDisplay(android.view.Display.DEFAULT_DISPLAY);
        android.graphics.Point size = new android.graphics.Point();
        display.getRealSize(size);
        return new Rect(0, 0, size.x, size.y);
    }

    private static WindowManager.LayoutParams overlayParams(int width, int height) {
        WindowManager.LayoutParams params = new WindowManager.LayoutParams(width, height,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                PixelFormat.TRANSLUCENT);
        params.gravity = Gravity.TOP | Gravity.START;
        params.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        return params;
    }

    // ---- 收起态：圆钮 ------------------------------------------------------------

    private void showBubble() {
        if (bubbleShown) {
            return;
        }
        if (bubble == null) {
            buildBubble();
        }
        try {
            windows.addView(bubble, bubbleParams);
            bubbleShown = true;
            renderBadge();
            renderStatus();
        } catch (RuntimeException error) {
            Log.w(TAG, "cannot show console bubble", error);
        }
    }

    private void hideBubble() {
        if (bubbleShown) {
            windows.removeViewImmediate(bubble);
            bubbleShown = false;
        }
    }

    private void buildBubble() {
        int size = dp(52);
        bubble = new FrameLayout(context);
        bubble.setContentDescription("NetherLink 控制台");
        View circle = new View(context);
        GradientDrawable shape = new GradientDrawable();
        shape.setShape(GradientDrawable.OVAL);
        shape.setColor(0xE61E2128);
        shape.setStroke(dp(1.5f), 0x66FFFFFF);
        circle.setBackground(shape);
        circle.setElevation(dp(6));
        bubble.addView(circle, new FrameLayout.LayoutParams(dp(46), dp(46), Gravity.CENTER));
        ImageView icon = icon(R.drawable.ic_terminal, TEXT, 24);
        icon.setElevation(dp(7));
        bubble.addView(icon, new FrameLayout.LayoutParams(dp(24), dp(24), Gravity.CENTER));
        statusDot = new View(context);
        statusDot.setElevation(dp(7));
        FrameLayout.LayoutParams dotParams = new FrameLayout.LayoutParams(dp(11), dp(11), Gravity.BOTTOM | Gravity.END);
        dotParams.setMargins(0, 0, dp(5), dp(5));
        bubble.addView(statusDot, dotParams);
        badge = new TextView(context);
        badge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        badge.setTypeface(Typeface.DEFAULT_BOLD);
        badge.setTextColor(Color.WHITE);
        badge.setGravity(Gravity.CENTER);
        badge.setMinWidth(dp(18));
        badge.setPadding(dp(4), 0, dp(4), 0);
        badge.setBackground(rounded(0xFFE5484D, 9));
        badge.setElevation(dp(8));
        bubble.addView(badge, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(18), Gravity.TOP | Gravity.END));

        bubbleParams = overlayParams(size, size);
        Rect bounds = screen();
        bubbleParams.x = bounds.width() - size;
        bubbleParams.y = bounds.height() / 3;

        bubble.setOnTouchListener(new DragListener() {
            private int startX;
            private int startY;

            @Override
            void onStart() {
                startX = bubbleParams.x;
                startY = bubbleParams.y;
            }

            @Override
            void onDrag(float dx, float dy) {
                bubbleParams.x = startX + Math.round(dx);
                bubbleParams.y = startY + Math.round(dy);
                windows.updateViewLayout(bubble, bubbleParams);
            }

            @Override
            void onEnd() {
                snapBubble(true);
            }

            @Override
            void onTap() {
                expand();
            }
        });
    }

    /** 贴到较近的左右边缘，并限制在屏幕内。 */
    private void snapBubble(boolean animate) {
        Rect bounds = screen();
        int size = bubbleParams.width;
        int targetX = bubbleParams.x + size / 2 < bounds.width() / 2 ? 0 : bounds.width() - size;
        bubbleParams.y = clamp(bubbleParams.y, dp(24), bounds.height() - size - dp(24));
        if (!animate) {
            bubbleParams.x = targetX;
            windows.updateViewLayout(bubble, bubbleParams);
            return;
        }
        ValueAnimator animator = ValueAnimator.ofInt(bubbleParams.x, targetX);
        animator.setDuration(180);
        animator.addUpdateListener(animation -> {
            if (!bubbleShown) {
                return;
            }
            bubbleParams.x = (int) animation.getAnimatedValue();
            windows.updateViewLayout(bubble, bubbleParams);
        });
        animator.start();
    }

    private void renderBadge() {
        if (badge == null) {
            return;
        }
        badge.setVisibility(unreadErrors > 0 ? View.VISIBLE : View.GONE);
        badge.setText(unreadErrors > 99 ? "99+" : String.valueOf(unreadErrors));
    }

    private void renderStatus() {
        GradientDrawable dot = new GradientDrawable();
        dot.setShape(GradientDrawable.OVAL);
        dot.setColor(connected ? SUCCESS : TEXT_TERTIARY);
        if (statusDot != null) {
            GradientDrawable ringed = new GradientDrawable();
            ringed.setShape(GradientDrawable.OVAL);
            ringed.setColor(connected ? SUCCESS : TEXT_TERTIARY);
            ringed.setStroke(dp(1.5f), 0xFF1E2128);
            statusDot.setBackground(ringed);
        }
        if (statusText != null) {
            headerDot.setBackground(dot);
            statusText.setText(connected ? (client != null && !client.isEmpty() ? client : "已连接") : "等待游戏");
            statusText.setTextColor(connected ? SUCCESS : TEXT_SECONDARY);
            if (entries.isEmpty()) {
                refreshList();
            }
        }
    }

    // ---- 展开态：面板 ------------------------------------------------------------

    private void expand() {
        if (panel == null) {
            buildPanel();
        }
        hideBubble();
        lastLandscape = landscape();
        layoutPanel();
        try {
            windows.addView(panel, panelParams);
            panelShown = true;
        } catch (RuntimeException error) {
            Log.w(TAG, "cannot show console panel", error);
            showBubble();
            return;
        }
        unreadErrors = 0;
        renderBadge();
        renderStatus();
        refreshList();
        refreshOutput();
        if (autoScroll && logAdapter.getCount() > 0) {
            logList.setSelection(logAdapter.getCount() - 1);
        }
    }

    private void collapse() {
        hidePanel();
        if (enabled) {
            showBubble();
        }
    }

    private void hidePanel() {
        if (panelShown) {
            setFocusable(false);
            windows.removeViewImmediate(panel);
            panelShown = false;
        }
    }

    private boolean landscape() {
        Rect bounds = screen();
        return bounds.width() > bounds.height();
    }

    /** 默认：横屏在右上角、约四成宽六成高；竖屏在底部、约四成高。用户拖动或调整过就用记下的位置。 */
    private void layoutPanel() {
        Rect bounds = screen();
        boolean landscape = bounds.width() > bounds.height();
        int[] frame = landscape ? landscapeFrame : portraitFrame;
        int x;
        int y;
        int w;
        int h;
        if (frame != null) {
            x = frame[0];
            y = frame[1];
            w = frame[2];
            h = frame[3];
        } else if (landscape) {
            w = Math.round(bounds.width() * 0.42f);
            h = Math.round(bounds.height() * 0.62f);
            x = bounds.width() - w - dp(8);
            y = dp(8);
        } else {
            w = bounds.width() - dp(16);
            h = Math.round(bounds.height() * 0.4f);
            x = dp(8);
            y = bounds.height() - h - dp(56);
        }
        applyFrame(x, y, w, h);
    }

    private void applyFrame(int x, int y, int w, int h) {
        Rect bounds = screen();
        w = clamp(w, Math.min(dp(280), bounds.width()), bounds.width());
        h = clamp(h, Math.min(dp(200), bounds.height()), bounds.height());
        panelParams.width = w;
        panelParams.height = h;
        panelParams.x = clamp(x, 0, bounds.width() - w);
        panelParams.y = clamp(y, 0, bounds.height() - h);
        panelParams.alpha = panelAlpha;
    }

    private void rememberFrame() {
        int[] frame = {panelParams.x, panelParams.y, panelParams.width, panelParams.height};
        if (landscape()) {
            landscapeFrame = frame;
        } else {
            portraitFrame = frame;
        }
    }

    private static int clamp(int value, int min, int max) {
        return Math.max(min, Math.min(value, Math.max(min, max)));
    }

    /** 只有要输入时才拿焦点；其余时间游戏照常接收按键和输入法。 */
    private void setFocusable(boolean focusable) {
        if (panelParams == null) {
            return;
        }
        boolean current = (panelParams.flags & WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE) == 0;
        if (current == focusable) {
            return;
        }
        if (focusable) {
            panelParams.flags &= ~WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE;
        } else {
            panelParams.flags |= WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE;
            InputMethodManager input = context.getSystemService(InputMethodManager.class);
            input.hideSoftInputFromWindow(panel.getWindowToken(), 0);
            panel.clearFocus();
        }
        if (panelShown) {
            windows.updateViewLayout(panel, panelParams);
        }
    }

    /** 面板根布局：拿到焦点时，返回键只交还焦点（再按一次才是游戏的返回）。 */
    private final class PanelRoot extends FrameLayout {
        PanelRoot(Context context) {
            super(context);
        }

        @Override
        public boolean dispatchKeyEvent(KeyEvent event) {
            if (event.getKeyCode() == KeyEvent.KEYCODE_BACK) {
                if (event.getAction() == KeyEvent.ACTION_UP) {
                    setFocusable(false);
                }
                return true;
            }
            return super.dispatchKeyEvent(event);
        }
    }

    private static final int EDGE_LEFT = 1;
    private static final int EDGE_RIGHT = 2;
    private static final int EDGE_BOTTOM = 4;

    /** 拖动边或角改变大小：拖左边时右边缘不动。 */
    private void addResizeHandle(int edges, FrameLayout.LayoutParams params, int topMargin) {
        params.topMargin = topMargin;
        View handle = (edges & EDGE_BOTTOM) != 0 && (edges & (EDGE_LEFT | EDGE_RIGHT)) != 0
                ? new ResizeGrip(context, (edges & EDGE_LEFT) != 0) : new View(context);
        handle.setContentDescription("调整大小");
        handle.setOnTouchListener(new DragListener() {
            private int startX;
            private int startW;
            private int startH;

            @Override
            void onStart() {
                startX = panelParams.x;
                startW = panelParams.width;
                startH = panelParams.height;
            }

            @Override
            void onDrag(float dx, float dy) {
                int x = startX;
                int w = startW;
                int h = startH;
                if ((edges & EDGE_RIGHT) != 0) {
                    w = startW + Math.round(dx);
                }
                if ((edges & EDGE_LEFT) != 0) {
                    int right = startX + startW;
                    w = clamp(startW - Math.round(dx), Math.min(dp(280), right), right);
                    x = right - w;
                }
                if ((edges & EDGE_BOTTOM) != 0) {
                    h = startH + Math.round(dy);
                }
                applyFrame(x, panelParams.y, w, h);
                windows.updateViewLayout(panel, panelParams);
            }

            @Override
            void onEnd() {
                rememberFrame();
            }
        });
        panel.addView(handle, params);
    }

    private void buildPanel() {
        panel = new PanelRoot(context);
        panel.setBackground(rounded(BG, 16));
        panelParams = overlayParams(dp(360), dp(280));
        panelParams.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;

        LinearLayout content = column();
        content.setPadding(dp(10), dp(6), dp(10), dp(10));
        panel.addView(content, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // 标题栏（一行）：拖动区（图标、标题、状态）、页签、操作
        LinearLayout header = row();
        LinearLayout dragArea = row();
        dragArea.addView(icon(R.drawable.ic_terminal, ACCENT, 18));
        dragArea.addView(text("控制台", 14, TEXT, true), startMargin(wrap(), 6));
        headerDot = new View(context);
        dragArea.addView(headerDot, startMargin(new LinearLayout.LayoutParams(dp(7), dp(7)), 10));
        statusText = text("", 12, TEXT_SECONDARY, false);
        statusText.setSingleLine(true);
        statusText.setEllipsize(TextUtils.TruncateAt.END);
        dragArea.addView(statusText, startMargin(weight(), 5));
        dragArea.setMinimumHeight(dp(36));
        dragArea.setOnTouchListener(new DragListener() {
            private int startX;
            private int startY;

            @Override
            void onStart() {
                startX = panelParams.x;
                startY = panelParams.y;
            }

            @Override
            void onDrag(float dx, float dy) {
                applyFrame(startX + Math.round(dx), startY + Math.round(dy), panelParams.width, panelParams.height);
                windows.updateViewLayout(panel, panelParams);
            }

            @Override
            void onEnd() {
                rememberFrame();
            }
        });
        header.addView(dragArea, weight());
        LinearLayout tabs = row();
        tabs.setBackground(rounded(SURFACE, 14));
        tabs.setPadding(dp(2), dp(2), dp(2), dp(2));
        logTab = tab("日志", v -> selectTab(true));
        runTab = tab("执行", v -> selectTab(false));
        tabs.addView(logTab);
        tabs.addView(runTab);
        header.addView(tabs, startMargin(wrap(), 6));
        header.addView(iconButton(R.drawable.ic_opacity, "透明度", v -> cycleOpacity()), startMargin(small(), 4));
        header.addView(iconButton(R.drawable.ic_minimize, "收起", v -> collapse()), small());
        header.addView(iconButton(R.drawable.ic_close, "关闭控制台", v -> {
            hidePanel();
            onClose.run();
        }), small());
        content.addView(header, fill());

        FrameLayout pages = new FrameLayout(context);
        logPage = buildLogPage();
        runPage = buildRunPage();
        pages.addView(logPage, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        pages.addView(runPage, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        content.addView(pages, topMargin(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f), 4));

        // 调整大小：左、右、下三条边和两个下角都能拖（右上角是常用位置，往左拖最顺手）
        int edge = dp(10);
        int top = dp(40); // 标题栏留给拖动整个面板
        addResizeHandle(EDGE_LEFT, new FrameLayout.LayoutParams(edge, ViewGroup.LayoutParams.MATCH_PARENT, Gravity.START), top);
        addResizeHandle(EDGE_RIGHT, new FrameLayout.LayoutParams(edge, ViewGroup.LayoutParams.MATCH_PARENT, Gravity.END), top);
        addResizeHandle(EDGE_BOTTOM, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, edge, Gravity.BOTTOM), 0);
        addResizeHandle(EDGE_LEFT | EDGE_BOTTOM, new FrameLayout.LayoutParams(dp(26), dp(26), Gravity.BOTTOM | Gravity.START), 0);
        addResizeHandle(EDGE_RIGHT | EDGE_BOTTOM, new FrameLayout.LayoutParams(dp(26), dp(26), Gravity.BOTTOM | Gravity.END), 0);
        selectTab(true);
        renderStatus();
    }

    private View buildLogPage() {
        LinearLayout page = column();
        LinearLayout tools = row();
        filterChips = new TextView[3];
        filterChips[FILTER_ALL] = chip("全部", v -> setFilter(FILTER_ALL));
        filterChips[FILTER_ERROR] = chip("错误", v -> setFilter(FILTER_ERROR));
        filterChips[FILTER_WARNING] = chip("警告", v -> setFilter(FILTER_WARNING));
        tools.addView(filterChips[FILTER_ALL]);
        tools.addView(filterChips[FILTER_ERROR], startMargin(wrap(), 4));
        tools.addView(filterChips[FILTER_WARNING], startMargin(wrap(), 4));
        tools.addView(new View(context), spacer());
        tools.addView(iconButton(R.drawable.ic_search, "搜索", v -> toggleSearch()), small());
        pauseButton = iconButton(R.drawable.ic_pause, "暂停跟随", v -> setAutoScroll(!autoScroll));
        tools.addView(pauseButton, small());
        tools.addView(iconButton(R.drawable.ic_copy, "复制", v -> copyVisible()), small());
        tools.addView(iconButton(R.drawable.ic_trash, "清空", v -> clearLogs()), small());
        page.addView(tools, fill());
        setFilter(FILTER_ALL);

        searchInput = input("搜索日志", false);
        searchInput.setVisibility(View.GONE);
        searchInput.addTextChangedListener(new SimpleWatcher(text -> {
            query = text.trim().toLowerCase(Locale.ROOT);
            refreshList();
        }));
        page.addView(searchInput, topMargin(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(34)), 4));

        FrameLayout listFrame = new FrameLayout(context);
        logList = logListView();
        logAdapter = new LogAdapter(entries);
        logList.setAdapter(logAdapter);
        logList.setTranscriptMode(AbsListView.TRANSCRIPT_MODE_NORMAL);
        logList.setOnItemClickListener((parent, view, position, id) -> toggleTraceback((Entry) logAdapter.getItem(position)));
        logList.setOnItemLongClickListener((parent, view, position, id) -> {
            copy(((Entry) logAdapter.getItem(position)).text.toString());
            return true;
        });
        logList.setOnScrollListener(new AbsListView.OnScrollListener() {
            private boolean touching;

            @Override
            public void onScrollStateChanged(AbsListView view, int state) {
                touching = state != SCROLL_STATE_IDLE;
            }

            @Override
            public void onScroll(AbsListView view, int first, int count, int total) {
                if (!touching) {
                    return; // 程序滚动（新日志、恢复位置）不改变跟随状态
                }
                boolean bottom = atBottom(logList);
                if (autoScroll && !bottom) {
                    setAutoScroll(false); // 用户往上翻：停在原处
                } else if (!autoScroll && bottom) {
                    setAutoScroll(true); // 翻回底部：恢复跟随
                }
            }
        });
        listFrame.addView(logList, matchParent());
        logEmpty = emptyText();
        listFrame.addView(logEmpty, matchParent());
        logList.setEmptyView(logEmpty);
        latestPill = text("回到最新", 12, ON_ACCENT, true);
        latestPill.setBackground(rounded(ACCENT, 14));
        latestPill.setPadding(dp(12), dp(5), dp(12), dp(5));
        latestPill.setOnClickListener(v -> setAutoScroll(true));
        latestPill.setVisibility(View.GONE);
        FrameLayout.LayoutParams pillParams = new FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        pillParams.bottomMargin = dp(8);
        listFrame.addView(latestPill, pillParams);
        page.addView(listFrame, topMargin(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f), 4));
        return page;
    }

    private View buildRunPage() {
        LinearLayout page = column();
        LinearLayout tools = row();
        sideChips = new TextView[2];
        sideChips[0] = chip("客户端", v -> setSide("client"));
        sideChips[1] = chip("服务端", v -> setSide("server"));
        tools.addView(sideChips[0]);
        tools.addView(sideChips[1], startMargin(wrap(), 4));
        tools.addView(new View(context), spacer());
        tools.addView(button("历史", false, this::showHistory));
        tools.addView(button("执行", true, v -> runCode()), startMargin(wrap(), 6));
        page.addView(tools, fill());
        setSide(side);

        codeInput = input("Python 代码，例如：\nimport mod.client.extraClientApi as clientApi\nprint(clientApi.GetLevelId())", true);
        page.addView(codeInput, topMargin(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 2f), 4));

        LinearLayout outputHeader = row();
        runHint = text("输出", 12, TEXT_SECONDARY, true);
        outputHeader.addView(runHint, weight());
        page.addView(outputHeader, topMargin(fill(), 6));

        FrameLayout outputFrame = new FrameLayout(context);
        outputList = logListView();
        outputAdapter = new LogAdapter(output);
        outputList.setAdapter(outputAdapter);
        outputList.setTranscriptMode(AbsListView.TRANSCRIPT_MODE_NORMAL);
        outputList.setOnItemClickListener((parent, view, position, id) -> toggleTraceback(output.get(position)));
        outputList.setOnItemLongClickListener((parent, view, position, id) -> {
            copy(output.get(position).text.toString());
            return true;
        });
        outputFrame.addView(outputList, matchParent());
        outputEmpty = emptyText();
        outputFrame.addView(outputEmpty, matchParent());
        outputList.setEmptyView(outputEmpty);
        page.addView(outputFrame, topMargin(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 3f), 4));
        return page;
    }

    // ---- 面板操作 ----------------------------------------------------------------

    private void selectTab(boolean logs) {
        setFocusable(false);
        logPage.setVisibility(logs ? View.VISIBLE : View.GONE);
        runPage.setVisibility(logs ? View.GONE : View.VISIBLE);
        styleTab(logTab, logs);
        styleTab(runTab, !logs);
        if (logs) {
            refreshList();
        } else {
            refreshOutput();
        }
    }

    private void setFilter(int value) {
        filter = value;
        for (int index = 0; index < filterChips.length; index++) {
            styleChip(filterChips[index], index == value);
        }
        if (logAdapter != null) {
            refreshList();
        }
    }

    private void setSide(String value) {
        side = value;
        styleChip(sideChips[0], "client".equals(value));
        styleChip(sideChips[1], "server".equals(value));
    }

    private void toggleSearch() {
        boolean show = searchInput.getVisibility() != View.VISIBLE;
        searchInput.setVisibility(show ? View.VISIBLE : View.GONE);
        if (!show) {
            searchInput.setText("");
            setFocusable(false);
        }
    }

    private void toggleTraceback(Entry entry) {
        if (entry.traceback) {
            entry.expanded = !entry.expanded;
            entry.invalidate();
            logAdapter.notifyDataSetChanged();
            outputAdapter.notifyDataSetChanged();
        }
    }

    private void setAutoScroll(boolean value) {
        autoScroll = value;
        logList.setTranscriptMode(value ? AbsListView.TRANSCRIPT_MODE_NORMAL : AbsListView.TRANSCRIPT_MODE_DISABLED);
        pauseButton.setImageResource(value ? R.drawable.ic_pause : R.drawable.ic_play);
        pauseButton.setContentDescription(value ? "暂停跟随" : "继续跟随");
        latestPill.setVisibility(value ? View.GONE : View.VISIBLE);
        if (value && logAdapter.getCount() > 0) {
            logList.setSelection(logAdapter.getCount() - 1);
        }
    }

    private void cycleOpacity() {
        panelAlpha = panelAlpha > 0.95f ? 0.8f : panelAlpha > 0.75f ? 0.6f : 1f;
        panelParams.alpha = panelAlpha;
        windows.updateViewLayout(panel, panelParams);
    }

    private void clearLogs() {
        NativeAgent.safaiaClear();
        entries.clear();
        errorCount = 0;
        warningCount = 0;
        unreadErrors = 0;
        refreshList();
        renderBadge();
    }

    private void copyVisible() {
        StringBuilder text = new StringBuilder();
        for (int index = 0; index < logAdapter.getCount(); index++) {
            Entry entry = (Entry) logAdapter.getItem(index);
            text.append(clock.format(new Date(entry.time))).append(' ').append(entry.text).append('\n');
        }
        copy(text.toString());
    }

    private void copy(String text) {
        ClipboardManager clipboard = context.getSystemService(ClipboardManager.class);
        clipboard.setPrimaryClip(ClipData.newPlainText("NetherLink 日志", text));
        Toast.makeText(context, "已复制", Toast.LENGTH_SHORT).show();
    }

    /** 执行后留在"执行"页：输出区只显示这次执行之后到达的日志。 */
    private void runCode() {
        String code = codeInput.getText().toString();
        if (code.trim().isEmpty()) {
            return;
        }
        long start = nextEntryId;
        int sent = NativeAgent.safaiaRun(side, code);
        if (sent == 0) {
            runHint.setText("没有连接上的游戏：进入世界后再执行");
            runHint.setTextColor(WARNING);
            return;
        }
        runHint.setText("server".equals(side) ? "输出 · 服务端" : "输出 · 客户端");
        runHint.setTextColor(TEXT_SECONDARY);
        runStartId = start;
        output.clear();
        refreshOutput();
        history.remove(code);
        history.add(0, code);
        while (history.size() > MAX_HISTORY) {
            history.remove(history.size() - 1);
        }
    }

    private void showHistory(View anchor) {
        if (history.isEmpty()) {
            Toast.makeText(context, "还没有执行过代码", Toast.LENGTH_SHORT).show();
            return;
        }
        PopupMenu menu = new PopupMenu(context, anchor);
        for (int index = 0; index < history.size(); index++) {
            String first = history.get(index).trim();
            int newline = first.indexOf('\n');
            String label = newline >= 0 ? first.substring(0, newline) + " …" : first;
            menu.getMenu().add(0, index, index, label.length() > 48 ? label.substring(0, 48) + "…" : label);
        }
        menu.setOnMenuItemClickListener(item -> {
            codeInput.setText(history.get(item.getItemId()));
            return true;
        });
        menu.show();
    }

    // ---- 日志行 ------------------------------------------------------------------

    private final class LogAdapter extends BaseAdapter {
        private List<Entry> source;

        LogAdapter(List<Entry> source) {
            this.source = source;
        }

        void setSource(List<Entry> next) {
            source = next;
            notifyDataSetChanged();
        }

        /** id 单调递增：二分查找。 */
        int indexOf(long id) {
            int low = 0;
            int high = source.size() - 1;
            while (low <= high) {
                int mid = (low + high) >>> 1;
                long value = source.get(mid).id;
                if (value < id) {
                    low = mid + 1;
                } else if (value > id) {
                    high = mid - 1;
                } else {
                    return mid;
                }
            }
            return -1;
        }

        @Override
        public int getCount() {
            return source.size();
        }

        @Override
        public Object getItem(int position) {
            return source.get(position);
        }

        @Override
        public long getItemId(int position) {
            return source.get(position).id;
        }

        @Override
        public View getView(int position, View convert, ViewGroup parent) {
            TextView view = convert instanceof TextView ? (TextView) convert : newLine();
            Entry entry = source.get(position);
            if (entry.rendered == null) {
                entry.rendered = render(entry);
            }
            view.setText(entry.rendered);
            view.setBackgroundColor("error".equals(entry.level) ? ERROR_ROW : Color.TRANSPARENT);
            return view;
        }

        /** 只在内容变化后构建一次：时间、级别颜色、traceback 折叠、超长截断。 */
        private CharSequence render(Entry entry) {
            SpannableStringBuilder line = new SpannableStringBuilder();
            line.append(clock.format(new Date(entry.time)));
            line.setSpan(new ForegroundColorSpan(TEXT_TERTIARY), 0, line.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            line.append("  ");
            int start = line.length();
            String body = entry.text.toString();
            if (entry.traceback && !entry.expanded && entry.lines > 3) {
                // 折叠：只留第一行和最后一行（异常本身）
                String last = body.substring(body.lastIndexOf('\n') + 1);
                body = body.substring(0, body.indexOf('\n')) + "\n    …（" + (entry.lines - 2) + " 行，点按展开）\n" + last;
            }
            if (body.length() > MAX_DISPLAY_CHARS) {
                body = body.substring(0, MAX_DISPLAY_CHARS) + " …（共 " + body.length() + " 字，长按复制全文）";
            }
            switch (entry.level) {
                case "input":
                    line.append("› ").append(body);
                    break;
                case "system":
                    line.append("— ").append(body);
                    break;
                default:
                    line.append(body);
                    break;
            }
            line.setSpan(new ForegroundColorSpan(colorOf(entry.level)), start, line.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            return line;
        }

        private TextView newLine() {
            TextView view = new TextView(context);
            view.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f);
            view.setTypeface(Typeface.MONOSPACE);
            view.setPadding(dp(4), dp(2), dp(4), dp(2));
            view.setLineSpacing(0, 1.1f);
            return view;
        }
    }

    private static int colorOf(String level) {
        switch (level) {
            case "error": return ERROR;
            case "warning": return WARNING;
            case "input": return ACCENT;
            case "system": return TEXT_SECONDARY;
            default: return TEXT;
        }
    }

    // ---- 手势 --------------------------------------------------------------------

    /** 区分点按与拖动：移动超过触摸阈值才算拖动。 */
    private abstract class DragListener implements View.OnTouchListener {
        private final int slop = ViewConfiguration.get(context).getScaledTouchSlop();
        private float downX;
        private float downY;
        private boolean dragging;

        abstract void onStart();

        abstract void onDrag(float dx, float dy);

        abstract void onEnd();

        void onTap() {}

        @Override
        public boolean onTouch(View view, MotionEvent event) {
            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    downX = event.getRawX();
                    downY = event.getRawY();
                    dragging = false;
                    onStart();
                    return true;
                case MotionEvent.ACTION_MOVE: {
                    float dx = event.getRawX() - downX;
                    float dy = event.getRawY() - downY;
                    if (!dragging && Math.hypot(dx, dy) > slop) {
                        dragging = true;
                    }
                    if (dragging) {
                        onDrag(dx, dy);
                    }
                    return true;
                }
                case MotionEvent.ACTION_UP:
                    if (dragging) {
                        onEnd();
                    } else {
                        view.performClick();
                        onTap();
                    }
                    return true;
                case MotionEvent.ACTION_CANCEL:
                    if (dragging) {
                        onEnd();
                    }
                    return true;
                default:
                    return false;
            }
        }
    }

    /** 下角的调整大小手柄：两道斜线（左下角镜像）。 */
    private final class ResizeGrip extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final boolean mirrored;

        ResizeGrip(Context context, boolean mirrored) {
            super(context);
            this.mirrored = mirrored;
            paint.setColor(TEXT_TERTIARY);
            paint.setStrokeWidth(dp(1.5f));
            paint.setStrokeCap(Paint.Cap.ROUND);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            float w = getWidth();
            float h = getHeight();
            float inset = dp(6);
            if (mirrored) {
                canvas.scale(-1, 1, w / 2, h / 2);
            }
            canvas.drawLine(w - inset, h - dp(14), w - dp(14), h - inset, paint);
            canvas.drawLine(w - inset, h - dp(9), w - dp(9), h - inset, paint);
        }
    }

    private static final class SimpleWatcher implements TextWatcher {
        interface Change {
            void onChange(String text);
        }

        private final Change change;

        SimpleWatcher(Change change) {
            this.change = change;
        }

        @Override
        public void beforeTextChanged(CharSequence s, int start, int count, int after) {}

        @Override
        public void onTextChanged(CharSequence s, int start, int before, int count) {}

        @Override
        public void afterTextChanged(Editable s) {
            change.onChange(s.toString());
        }
    }

    // ---- 小组件 ------------------------------------------------------------------

    private GradientDrawable rounded(int color, float radius) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setColor(color);
        drawable.setCornerRadius(dp(radius));
        return drawable;
    }

    private LinearLayout row() {
        LinearLayout layout = new LinearLayout(context);
        layout.setOrientation(LinearLayout.HORIZONTAL);
        layout.setGravity(Gravity.CENTER_VERTICAL);
        return layout;
    }

    private LinearLayout column() {
        LinearLayout layout = new LinearLayout(context);
        layout.setOrientation(LinearLayout.VERTICAL);
        return layout;
    }

    private TextView text(String value, float sp, int color, boolean bold) {
        TextView view = new TextView(context);
        view.setText(value);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        view.setTextColor(color);
        if (bold) {
            view.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        }
        return view;
    }

    private TextView emptyText() {
        TextView view = text("", 12, TEXT_SECONDARY, false);
        view.setGravity(Gravity.CENTER);
        view.setLineSpacing(0, 1.3f);
        return view;
    }

    private ListView logListView() {
        ListView list = new ListView(context);
        list.setDivider(null);
        list.setSelector(new ColorDrawable(Color.TRANSPARENT));
        list.setBackground(rounded(SURFACE, 10));
        list.setPadding(dp(6), dp(4), dp(6), dp(4));
        list.setClipToPadding(false);
        return list;
    }

    private ImageView icon(int resource, int color, float sizeDp) {
        ImageView view = new ImageView(context);
        view.setImageResource(resource);
        view.setColorFilter(color);
        view.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        return view;
    }

    private ImageView iconButton(int resource, String description, View.OnClickListener onClick) {
        ImageView view = icon(resource, TEXT_SECONDARY, 18);
        view.setPadding(dp(7), dp(7), dp(7), dp(7));
        view.setContentDescription(description);
        view.setBackground(context.getDrawable(android.R.drawable.list_selector_background));
        view.setOnClickListener(onClick);
        return view;
    }

    private TextView tab(String label, View.OnClickListener onClick) {
        TextView view = text(label, 12, TEXT_SECONDARY, true);
        view.setPadding(dp(10), dp(4), dp(10), dp(4));
        view.setOnClickListener(onClick);
        return view;
    }

    private void styleTab(TextView view, boolean selected) {
        view.setTextColor(selected ? ON_ACCENT : TEXT_SECONDARY);
        view.setBackground(rounded(selected ? ACCENT : Color.TRANSPARENT, 12));
    }

    private TextView chip(String label, View.OnClickListener onClick) {
        TextView view = text(label, 11, TEXT_SECONDARY, true);
        view.setPadding(dp(9), dp(4), dp(9), dp(4));
        view.setOnClickListener(onClick);
        styleChip(view, false);
        return view;
    }

    private void styleChip(TextView view, boolean selected) {
        view.setTextColor(selected ? TEXT : TEXT_SECONDARY);
        view.setBackground(rounded(selected ? SURFACE_HIGH : SURFACE, 11));
    }

    private TextView button(String label, boolean primary, View.OnClickListener onClick) {
        TextView view = text(label, 12, primary ? ON_ACCENT : TEXT, true);
        view.setGravity(Gravity.CENTER);
        view.setMinWidth(dp(52));
        view.setPadding(dp(12), dp(5), dp(12), dp(5));
        view.setBackground(rounded(primary ? ACCENT : SURFACE_HIGH, 13));
        view.setOnClickListener(onClick);
        return view;
    }

    /** 点输入框时让面板获取焦点并弹出输入法。 */
    private EditText input(String hint, boolean multiline) {
        EditText edit = new EditText(context);
        edit.setHint(hint);
        edit.setHintTextColor(TEXT_TERTIARY);
        edit.setTextColor(TEXT);
        edit.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        edit.setBackground(rounded(SURFACE, 10));
        edit.setPadding(dp(10), dp(6), dp(10), dp(6));
        if (multiline) {
            edit.setTypeface(Typeface.MONOSPACE);
            edit.setGravity(Gravity.TOP | Gravity.START);
            edit.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE
                    | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
            edit.setHorizontallyScrolling(false);
        } else {
            edit.setSingleLine(true);
            edit.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        }
        edit.setOnTouchListener((view, event) -> {
            if (event.getActionMasked() == MotionEvent.ACTION_UP) {
                setFocusable(true);
                view.post(() -> {
                    view.requestFocus();
                    context.getSystemService(InputMethodManager.class).showSoftInput(view, 0);
                });
            }
            return false;
        });
        return edit;
    }

    private static LinearLayout.LayoutParams fill() {
        return new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
    }

    private static LinearLayout.LayoutParams wrap() {
        return new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
    }

    private static LinearLayout.LayoutParams weight() {
        return new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
    }

    /** 撑开一行的空白：高度必须为 0，WRAP_CONTENT 的空 View 会把整行撑到父布局那么高。 */
    private static LinearLayout.LayoutParams spacer() {
        return new LinearLayout.LayoutParams(0, 0, 1f);
    }

    private LinearLayout.LayoutParams small() {
        return new LinearLayout.LayoutParams(dp(32), dp(32));
    }

    private static FrameLayout.LayoutParams matchParent() {
        return new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT);
    }

    private LinearLayout.LayoutParams startMargin(LinearLayout.LayoutParams params, float dpValue) {
        params.setMarginStart(dp(dpValue));
        return params;
    }

    private LinearLayout.LayoutParams topMargin(LinearLayout.LayoutParams params, float dpValue) {
        params.topMargin = dp(dpValue);
        return params;
    }
}
