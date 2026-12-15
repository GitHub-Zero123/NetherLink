package dev.netherlink.app;

import android.content.Intent;
import android.os.Build;
import android.os.Bundle;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import dev.netherlink.BuildConfig;
import dev.netherlink.R;
import dev.netherlink.app.ui.Palette;
import dev.netherlink.app.ui.Ui;

/** 设置：外观（主题、强调色），以及诊断信息、首次向导与版本。 */
public final class SettingsActivity extends NlActivity {
    private static final String[] THEMES = {"跟随系统", "浅色", "深色"};
    private static final String[] ACCENTS = {"跟随壁纸", "经典蓝"};

    private Ui ui;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        ui = new Ui(this, Palette.of(this));
        Screens.applyWindow(this, ui.palette);
        setContentView(buildLayout());
    }

    private View buildLayout() {
        Palette p = ui.palette;
        LinearLayout root = ui.column();
        root.setBackgroundColor(p.background);
        LinearLayout bar = ui.row();
        bar.setPadding(ui.dp(4), ui.dp(8), ui.dp(8), ui.dp(4));
        bar.addView(ui.iconButton(R.drawable.ic_arrow_left, "返回", v -> finish()));
        bar.addView(ui.text("设置", 22, p.text, true), ui.start(Ui.weight(), 4));
        root.addView(bar, Ui.fill());

        ScrollView scroll = new ScrollView(this);
        LinearLayout body = ui.column();
        body.setPadding(ui.dp(16), ui.dp(8), ui.dp(16), ui.dp(24));
        body.setClipToPadding(false);
        scroll.addView(body);
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        body.addView(sectionLabel("外观"));
        LinearLayout appearance = ui.card();
        appearance.addView(ui.text("主题", 16, p.text, true));
        appearance.addView(ui.caption("跟随系统时，随手机的深色模式自动切换"), ui.top(Ui.fill(), 4));
        appearance.addView(ui.segmented(THEMES, Appearance.theme(this), this::selectTheme), ui.top(Ui.fill(), 14));
        appearance.addView(ui.divider(), ui.top(Ui.fill(), 20));
        appearance.addView(ui.text("强调色", 16, p.text, true), ui.top(Ui.fill(), 20));
        boolean wallpaper = Appearance.supportsWallpaperAccent();
        appearance.addView(ui.caption(wallpaper ? "跟随壁纸时，按壁纸配色自动取色"
                : "当前系统不支持壁纸取色（需要 Android 12 及以上），使用经典蓝"), ui.top(Ui.fill(), 4));
        LinearLayout accents = ui.segmented(ACCENTS, wallpaper ? Appearance.accent(this) : Appearance.ACCENT_CLASSIC,
                wallpaper ? this::selectAccent : null);
        accents.setAlpha(wallpaper ? 1f : 0.5f);
        appearance.addView(accents, ui.top(Ui.fill(), 14));
        appearance.addView(swatches(), ui.top(Ui.fill(), 16));
        body.addView(appearance, ui.top(Ui.fill(), 8));

        body.addView(sectionLabel("其他"), ui.top(Ui.fill(), 20));
        LinearLayout other = ui.card();
        other.setPadding(ui.dp(16), ui.dp(4), ui.dp(16), ui.dp(4));
        other.addView(ui.listRow(R.drawable.ic_activity, p.textSecondary, "诊断信息", "游戏会话时间线与后台服务状态", null,
                v -> startActivity(new Intent(this, DiagnosticsActivity.class))), Ui.fill());
        other.addView(ui.listRow(R.drawable.ic_cube, p.textSecondary, "重新运行首次向导", "重新确认 dev 版、后台权限与电脑连接", null,
                v -> startActivity(new Intent(this, OnboardingActivity.class))), Ui.fill());
        TextView version = ui.text(BuildConfig.VERSION_NAME, 15, p.textSecondary, false);
        other.addView(ui.listRow(R.drawable.ic_help, p.textSecondary, "版本", "Android " + Build.VERSION.RELEASE, version, null), Ui.fill());
        body.addView(other, ui.top(Ui.fill(), 8));
        return root;
    }

    private TextView sectionLabel(String text) {
        TextView label = ui.label(text);
        label.setTextColor(ui.palette.textTertiary);
        label.setPadding(ui.dp(8), ui.dp(8), 0, 0);
        return label;
    }

    /** 当前配色的预览：强调色、容器色与成功色。 */
    private LinearLayout swatches() {
        Palette p = ui.palette;
        LinearLayout row = ui.row();
        int[][] colors = {{p.accent, p.onAccent}, {p.accentContainer, p.onAccentContainer}, {p.surfaceHigh, p.textSecondary}};
        String[] labels = {"主色", "容器", "表面"};
        for (int index = 0; index < colors.length; index++) {
            TextView chip = ui.text(labels[index], 13, colors[index][1], true);
            chip.setGravity(android.view.Gravity.CENTER);
            chip.setMinHeight(ui.dp(36));
            chip.setBackground(ui.rounded(colors[index][0], 12));
            LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (index > 0) {
                params.setMarginStart(ui.dp(8));
            }
            row.addView(chip, params);
        }
        return row;
    }

    private void selectTheme(int theme) {
        Appearance.setTheme(this, theme);
        // Android 12+ 由系统切换并重建页面；更早的系统自己重建
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S) {
            recreate();
        } else {
            setContentView(buildLayout()); // 系统重建前先更新选中态，避免闪回旧选项
        }
    }

    private void selectAccent(int accent) {
        Appearance.setAccent(this, accent);
        recreate();
    }
}
