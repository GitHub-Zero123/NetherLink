package dev.netherlink.app;

import android.content.Context;

import java.io.File;
import java.io.IOException;

/** 首次向导是否已完成（私有目录中的标记文件）。 */
final class Onboarding {
    private static final String FLAG = "onboarding-done";

    private Onboarding() {}

    static boolean isDone(Context context) {
        return new File(context.getFilesDir(), FLAG).isFile();
    }

    static void markDone(Context context) {
        try {
            if (!new File(context.getFilesDir(), FLAG).createNewFile()) {
                return;
            }
        } catch (IOException ignored) {
            // 下次仍会显示向导
        }
    }
}
