package dev.netherlink.agent;

import android.content.Context;
import android.graphics.PixelFormat;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import org.json.JSONObject;

import java.util.Locale;

import dev.netherlink.app.ui.Palette;

/**
 * 同步 Mod 时的提示悬浮窗（来源可能是局域网电脑，也可能是以后的远程或云端环境，文案不写来源）：顶部居中的小卡片，显示文件数与字节进度，完成后停留片刻自动消失。
 * 系统悬浮窗（TYPE_APPLICATION_OVERLAY），所以在游戏里、NetherLink 界面上、其他 App 上都能看到；
 * 不可触摸、不抢焦点，不影响操作。没有悬浮窗权限时只记日志。
 * 进度来自原生 agent 的 sync.progress 事件（AgentBridge 转发，任意线程调用）。
 */
final class SyncOverlay {
    private static final String TAG = "NetherLink";
    private static final long DONE_LINGER_MS = 1500;
    private static final long FAILED_LINGER_MS = 5000;

    private static SyncOverlay instance;

    private final Context context;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Runnable hide = this::hide;
    private LinearLayout card;
    private TextView title;
    private TextView detail;
    private ProgressBar bar;
    private boolean shown;

    private SyncOverlay(Context context) {
        this.context = context.getApplicationContext();
    }

    static void onEvent(Context context, JSONObject event) {
        synchronized (SyncOverlay.class) {
            if (instance == null) {
                instance = new SyncOverlay(context);
            }
        }
        instance.main.post(() -> instance.apply(event));
    }

    private void apply(JSONObject event) {
        if (!Settings.canDrawOverlays(context)) {
            Log.i(TAG, "sync " + event + " (no overlay permission)");
            return;
        }
        main.removeCallbacks(hide);
        String phase = event.optString("phase");
        long files = event.optLong("files");
        long bytes = event.optLong("bytes");
        switch (phase) {
            case "start":
                show();
                title.setText("正在同步 Mod");
                detail.setText(String.format(Locale.ROOT, "0 / %d 个文件 · %s", files, size(bytes)));
                bar.setIndeterminate(bytes == 0);
                bar.setProgress(0);
                break;
            case "progress":
                show();
                long done = event.optLong("bytes_done");
                title.setText("正在同步 Mod");
                detail.setText(String.format(Locale.ROOT, "%d / %d 个文件 · %s / %s",
                        event.optLong("completed"), files, size(done), size(bytes)));
                bar.setIndeterminate(false);
                bar.setProgress(bytes > 0 ? (int) (done * 1000 / bytes) : 0);
                break;
            case "done":
                show();
                title.setText("Mod 同步完成");
                detail.setText(String.format(Locale.ROOT, "%d 个文件 · %s", event.optLong("completed"), size(event.optLong("bytes"))));
                bar.setIndeterminate(false);
                bar.setProgress(1000);
                main.postDelayed(hide, DONE_LINGER_MS);
                break;
            case "failed":
                show();
                title.setText("Mod 同步失败");
                detail.setText(event.optString("message"));
                main.postDelayed(hide, FAILED_LINGER_MS);
                break;
            default:
                break;
        }
    }

    private void show() {
        if (shown) {
            return;
        }
        if (card == null) {
            build();
        }
        WindowManager.LayoutParams params = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT, WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                PixelFormat.TRANSLUCENT);
        params.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        params.y = statusBarHeight() + dp(8); // 状态栏下方；游戏全屏时状态栏隐藏，位置也一样可用
        params.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        try {
            context.getSystemService(WindowManager.class).addView(card, params);
            shown = true;
        } catch (RuntimeException e) {
            Log.w(TAG, "sync overlay failed", e);
        }
    }

    private void hide() {
        if (!shown) {
            return;
        }
        try {
            context.getSystemService(WindowManager.class).removeView(card);
        } catch (RuntimeException e) {
            Log.w(TAG, "sync overlay remove failed", e);
        }
        shown = false;
    }

    private void build() {
        Palette palette = Palette.of(context);
        card = new LinearLayout(context);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(16), dp(10), dp(16), dp(12));
        card.setMinimumWidth(dp(260));
        GradientDrawable background = new GradientDrawable();
        background.setColor(Palette.alpha(palette.surfaceHigh, 0.94f));
        background.setCornerRadius(dp(16));
        background.setStroke(dp(1), palette.cardStroke);
        card.setBackground(background);
        card.setElevation(dp(6));

        title = new TextView(context);
        title.setTextSize(14);
        title.setTextColor(palette.text);
        title.getPaint().setFakeBoldText(true);
        card.addView(title);

        detail = new TextView(context);
        detail.setTextSize(12);
        detail.setTextColor(palette.textSecondary);
        detail.setMaxLines(3);
        card.addView(detail);

        bar = new ProgressBar(context, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        LinearLayout.LayoutParams barParams = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(4));
        barParams.topMargin = dp(8);
        card.addView(bar, barParams);
    }

    private static String size(long bytes) {
        if (bytes < 1024) {
            return bytes + " B";
        }
        if (bytes < 1024 * 1024) {
            return String.format(Locale.ROOT, "%.1f KB", bytes / 1024.0);
        }
        return String.format(Locale.ROOT, "%.1f MB", bytes / (1024.0 * 1024.0));
    }

    private int statusBarHeight() {
        int id = context.getResources().getIdentifier("status_bar_height", "dimen", "android");
        return id > 0 ? context.getResources().getDimensionPixelSize(id) : dp(24);
    }

    private int dp(float value) {
        return Math.round(value * context.getResources().getDisplayMetrics().density);
    }
}
