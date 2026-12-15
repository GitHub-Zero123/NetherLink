package dev.netherlink.app;

import android.app.Activity;
import android.content.Context;
import android.os.Bundle;

/** 本应用各页面的基类：应用外观设置，设置变化后回到前台时自动重建。 */
public abstract class NlActivity extends Activity {
    private int appearanceGeneration;

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(Appearance.wrap(base));
    }

    @Override
    protected void onCreate(Bundle saved) {
        appearanceGeneration = Appearance.generation();
        super.onCreate(saved);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (appearanceGeneration != Appearance.generation()) {
            appearanceGeneration = Appearance.generation();
            recreate();
        }
    }
}
