package dev.netherlink.testtools;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.Intent;
import android.os.Bundle;
import android.view.View;
import android.view.ViewGroup;
import android.view.inspector.WindowInspector;
import android.widget.TextView;

import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Predicate;

/** 真机手动触发的路线选择冒烟测试，只操作本应用窗口。 */
public final class RouteSmoke extends Instrumentation {
    private String choice;

    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        choice = args.getString("choice", "list");
        start();
    }

    private View find(View view, Predicate<View> predicate) {
        if (predicate.test(view)) return view;
        if (view instanceof ViewGroup group) {
            for (int i = 0; i < group.getChildCount(); i++) {
                View hit = find(group.getChildAt(i), predicate);
                if (hit != null) return hit;
            }
        }
        return null;
    }

    private View await(Predicate<View> predicate) throws Exception {
        AtomicReference<View> result = new AtomicReference<>();
        for (int attempt = 0; attempt < 80; attempt++) {
            runOnMainSync(() -> {
                for (View window : WindowInspector.getGlobalWindowViews()) {
                    View v = find(window, predicate);
                    if (v != null) {
                        result.set(v);
                        break;
                    }
                }
            });
            if (result.get() != null) return result.get();
            Thread.sleep(100);
        }
        throw new IllegalStateException("View not found");
    }

    @Override public void onStart() {
        Bundle result = new Bundle();
        try {
            Intent intent = new Intent().setClassName(getTargetContext(), "dev.netherlink.app.LauncherActivity")
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivitySync(intent);
            View button = await(v -> v instanceof TextView t && t.getText().toString().startsWith("当前连接 ·"));
            runOnMainSync(button::performClick);
            View apply = await(v -> v instanceof TextView t && "保存".contentEquals(t.getText()));
            if ("list".equals(choice)) {
                await(v -> v instanceof TextView t && "自动选择".contentEquals(t.getText()));
                Thread.sleep(6000); // 给 adb screencap 留出窗口
            } else {
                boolean auto = "auto".equals(choice);
                String label = auto ? "自动选择" : choice;
                View target = await(v -> v instanceof TextView t && label.contentEquals(t.getText()));
                runOnMainSync(() -> {
                    View row = target;
                    while (!row.isClickable() && row.getParent() instanceof View parent) row = parent;
                    row.performClick();
                    apply.performClick();
                });
                await(v -> v instanceof TextView t && t.getText().toString().startsWith("当前连接 · ")
                        && t.getText().toString().endsWith("自动") == auto);
            }
            finish(Activity.RESULT_OK, result);
        } catch (Exception e) {
            result.putString("error", e.toString());
            finish(Activity.RESULT_CANCELED, result);
        }
    }
}
