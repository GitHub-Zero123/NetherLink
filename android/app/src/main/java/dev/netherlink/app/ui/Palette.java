package dev.netherlink.app.ui;

import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Color;
import android.os.Build;

/**
 * 界面配色。Android 12+ 默认使用系统动态取色（壁纸取色），与 PC 配对窗口跟随 Windows 主题色是同一个思路；
 * 用户在外观设置中选择"经典蓝"或系统不支持取色时，使用固定的中性配色加蓝色强调色。
 * 状态色（成功、警告、错误）固定，保证含义稳定。
 */
public final class Palette {
    public final boolean dark;
    public final int background;
    public final int surface;
    public final int surfaceHigh;
    public final int outline;
    public final int text;
    public final int textSecondary;
    public final int textTertiary;
    public final int accent;
    public final int onAccent;
    public final int accentContainer;
    public final int onAccentContainer;
    public final int success;
    public final int successContainer;
    public final int warning;
    public final int warningContainer;
    public final int danger;
    public final int dangerContainer;
    public final int ripple;
    public final int shadow;       // 卡片阴影色（浅色模式下带一点蓝灰，比纯黑柔和）
    public final int cardStroke;   // 卡片描边：浅色模式极淡，深色模式靠它区分层级

    private Palette(Context context) {
        dark = (context.getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK)
                == Configuration.UI_MODE_NIGHT_YES;
        if (dev.netherlink.app.Appearance.useDynamicColor(context)) {
            background = sys(context, dark ? android.R.color.system_neutral1_900 : android.R.color.system_neutral1_50);
            surface = sys(context, dark ? android.R.color.system_neutral1_800 : android.R.color.system_neutral1_10);
            surfaceHigh = sys(context, dark ? android.R.color.system_neutral2_700 : android.R.color.system_neutral2_50);
            outline = sys(context, dark ? android.R.color.system_neutral2_700 : android.R.color.system_neutral2_100);
            text = sys(context, dark ? android.R.color.system_neutral1_50 : android.R.color.system_neutral1_900);
            textSecondary = sys(context, dark ? android.R.color.system_neutral2_200 : android.R.color.system_neutral2_700);
            textTertiary = sys(context, dark ? android.R.color.system_neutral2_400 : android.R.color.system_neutral2_500);
            accent = sys(context, dark ? android.R.color.system_accent1_200 : android.R.color.system_accent1_600);
            onAccent = sys(context, dark ? android.R.color.system_accent1_800 : android.R.color.system_accent1_0);
            accentContainer = sys(context, dark ? android.R.color.system_accent1_700 : android.R.color.system_accent1_100);
            onAccentContainer = sys(context, dark ? android.R.color.system_accent1_100 : android.R.color.system_accent1_900);
        } else {
            background = dark ? 0xFF121316 : 0xFFF3F4F7;
            surface = dark ? 0xFF1D1F23 : 0xFFFFFFFF;
            surfaceHigh = dark ? 0xFF2A2D33 : 0xFFEEF0F4;
            outline = dark ? 0xFF3A3D44 : 0xFFDDE0E6;
            text = dark ? 0xFFE6E8EC : 0xFF1A1C20;
            textSecondary = dark ? 0xFFB4B8C0 : 0xFF50545C;
            textTertiary = dark ? 0xFF8A8F98 : 0xFF7A7F88;
            accent = dark ? 0xFFA9C3FF : 0xFF2D5FD3;
            onAccent = dark ? 0xFF002E6E : 0xFFFFFFFF;
            accentContainer = dark ? 0xFF1E3F82 : 0xFFDCE6FF;
            onAccentContainer = dark ? 0xFFDCE6FF : 0xFF0A2A63;
        }
        success = dark ? 0xFF7DD3A0 : 0xFF1B7F45;
        successContainer = dark ? 0xFF1C3A2A : 0xFFDDF3E5;
        warning = dark ? 0xFFF2C46B : 0xFF9A5B00;
        warningContainer = dark ? 0xFF3D3016 : 0xFFFCEFD5;
        danger = dark ? 0xFFF4A39C : 0xFFB3261E;
        dangerContainer = dark ? 0xFF41201E : 0xFFFBE3E1;
        ripple = dark ? 0x33FFFFFF : 0x1F000000;
        shadow = dark ? 0xFF000000 : 0xFF1B2440;
        cardStroke = dark ? 0x14FFFFFF : 0x0D1B2440;
    }

    public static Palette of(Context context) {
        return new Palette(context);
    }

    private static int sys(Context context, int id) {
        return context.getColor(id);
    }

    public static int alpha(int color, float alpha) {
        return Color.argb(Math.round(Color.alpha(color) * alpha), Color.red(color), Color.green(color), Color.blue(color));
    }
}
