package com.facebook.react.bridge;

import java.util.function.BiConsumer;

/**
 * dev 版引擎 nativeJsCall 回调的对象契约（类名与方法签名由引擎决定，不是 React Native 的 API）。
 * dev 版 APK 不包含此类，由 NetherLink 提供；只在游戏类加载器中使用。
 */
public final class Callback {
    private final BiConsumer<Integer, String> completed;

    public Callback(BiConsumer<Integer, String> completed) {
        this.completed = completed;
    }

    /** 引擎回调：code 为 0 表示 Python 调用成功，result 为 JSON（{"ret": ...}）。 */
    public void Result(int code, String result) {
        completed.accept(code, result);
    }

    public void Reject(int code) {
        completed.accept(code, "{\"error\":\"rejected\"}");
    }
}
