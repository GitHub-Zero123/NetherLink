package com.facebook.react.bridge;

/**
 * dev 版引擎 nativeJsCall 回调的对象契约（类名与方法签名由引擎决定，不是 React Native 的 API）。
 * dev 版 APK 不包含此类，由 NetherLink 提供；只在游戏类加载器中使用。
 */
public final class Callback {
    public interface Listener {
        /**
         * @param code     Result 的返回码（0 表示 Python 调用成功）或 Reject 的拒绝码
         * @param result   Result 的 JSON（{"ret": ...}）；被拒绝时为 null
         * @param rejected true 表示引擎拒绝了这次调用，代码没有执行，可以安全重试
         */
        void onComplete(int code, String result, boolean rejected);
    }

    private final Listener listener;

    public Callback(Listener listener) {
        this.listener = listener;
    }

    public void Result(int code, String result) {
        listener.onComplete(code, result, false);
    }

    public void Reject(int code) {
        listener.onComplete(code, null, true);
    }
}
