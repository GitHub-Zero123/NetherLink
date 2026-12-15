package dev.netherlink.app;

import android.app.Activity;
import android.view.Window;

import dev.netherlink.app.ui.Palette;

/** 各页面共用的窗口设置。 */
final class Screens {
    private Screens() {}

    static void applyWindow(Activity activity, Palette palette) {
        Window window = activity.getWindow();
        window.setStatusBarColor(palette.background);
        window.setNavigationBarColor(palette.background);
        window.getDecorView().setBackgroundColor(palette.background);
    }
}
