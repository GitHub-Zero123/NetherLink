package dev.netherlink.game;

import android.app.Activity;

import com.facebook.react.bridge.Callback;

/**
 * 游戏内 Python 桥：经 libnetherlink_game.so 转发到 dev 版引擎导出的 nativeJsCall。
 * 只在游戏类加载器中加载，保证与 libminecraftpe.so 处在同一个 linker namespace。
 */
final class EngineBridge {
    static {
        System.loadLibrary("netherlink_game");
    }

    private static boolean initialized;

    private EngineBridge() {}

    static synchronized void initialize(String enginePath) {
        if (!initialized) {
            nativeInitialize(enginePath);
            initialized = true;
        }
    }

    /** message：{"module_name":..., "func_name":..., "args":[...], "use_instance":false} */
    static void call(Activity activity, String message, Callback callback) {
        nativeJsCall(activity, message, callback);
    }

    private static native void nativeInitialize(String enginePath);

    private static native void nativeJsCall(Object activity, String message, Object callback);
}
