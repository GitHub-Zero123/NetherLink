package com.mojang.minecraftpe;

/**
 * 只参与编译的声明。运行时由 dev 版（com.netease.mctest）提供真实实现：
 * public class MainActivity extends com.google.androidgamesdk.GameActivity。
 * 这里只声明 NetherLink 的薄子类需要覆盖的部分（签名已与 dev 3.10.100.301421 的 dex 核对），
 * 不要在这里添加任何实现。
 */
public class MainActivity extends android.app.Activity {
    /** native 层在登录流程中回调，用于初始化网易 SDK。 */
    public boolean unisdkInit() {
        throw new UnsupportedOperationException("compile-only");
    }

    /** native 层上报运行时状态（JSON），其中包含 engineIsReady、top_screen 等。 */
    public void setRuntimeMsg(String message) {
        throw new UnsupportedOperationException("compile-only");
    }

    /** native 层每帧回调。 */
    public void tick() {
        throw new UnsupportedOperationException("compile-only");
    }
}
