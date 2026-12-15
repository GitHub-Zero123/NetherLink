package dev.netherlink.app;

import android.app.UiModeManager;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.os.Build;

/**
 * 外观设置：主题（跟随系统 / 浅色 / 深色）与强调色（跟随壁纸 / 经典蓝）。只影响本应用自己的界面。
 *
 * - Android 12+：主题交给系统的单应用深色模式（UiModeManager.setApplicationNightMode），系统负责保存并让界面立即生效；
 * - 更早的系统：每个页面在 attachBaseContext 中覆盖界面配置（见 NlActivity）；
 * - 强调色只在 Android 12+ 上可选（更早的系统没有壁纸取色）。
 * 设置只在主进程读写；游戏进程与 agent 不使用。
 */
public final class Appearance {
    public static final int THEME_SYSTEM = 0;
    public static final int THEME_LIGHT = 1;
    public static final int THEME_DARK = 2;

    public static final int ACCENT_WALLPAPER = 0;
    public static final int ACCENT_CLASSIC = 1;

    private static final String PREFS = "appearance";
    private static final String KEY_THEME = "theme";
    private static final String KEY_ACCENT = "accent";

    /** 设置变化的次数：页面回到前台时比较，不同则重建以应用新外观。 */
    private static int generation;

    private Appearance() {}

    private static SharedPreferences prefs(Context context) {
        return context.getApplicationContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    public static int theme(Context context) {
        return prefs(context).getInt(KEY_THEME, THEME_SYSTEM);
    }

    public static int accent(Context context) {
        return prefs(context).getInt(KEY_ACCENT, ACCENT_WALLPAPER);
    }

    public static boolean supportsWallpaperAccent() {
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.S;
    }

    /** 是否使用系统动态取色（Palette 据此选择配色）。 */
    public static boolean useDynamicColor(Context context) {
        return supportsWallpaperAccent() && accent(context) == ACCENT_WALLPAPER;
    }

    public static void setTheme(Context context, int theme) {
        if (theme == theme(context)) {
            return;
        }
        prefs(context).edit().putInt(KEY_THEME, theme).apply();
        generation++;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            UiModeManager manager = context.getSystemService(UiModeManager.class);
            manager.setApplicationNightMode(theme == THEME_DARK ? UiModeManager.MODE_NIGHT_YES
                    : theme == THEME_LIGHT ? UiModeManager.MODE_NIGHT_NO : UiModeManager.MODE_NIGHT_AUTO);
        }
    }

    public static void setAccent(Context context, int accent) {
        if (accent == accent(context)) {
            return;
        }
        prefs(context).edit().putInt(KEY_ACCENT, accent).apply();
        generation++;
    }

    static int generation() {
        return generation;
    }

    /**
     * Android 12 以下：按设置覆盖界面配置中的深色标志。Android 12+ 由系统处理，原样返回。
     */
    static Context wrap(Context base) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            return base;
        }
        int theme = theme(base);
        if (theme == THEME_SYSTEM) {
            return base;
        }
        Configuration configuration = new Configuration(base.getResources().getConfiguration());
        int night = theme == THEME_DARK ? Configuration.UI_MODE_NIGHT_YES : Configuration.UI_MODE_NIGHT_NO;
        configuration.uiMode = (configuration.uiMode & ~Configuration.UI_MODE_NIGHT_MASK) | night;
        return base.createConfigurationContext(configuration);
    }
}
