package dev.netherlink.agent;

/** libnetherlink_agent.so 的 Java 入口。只在主进程 / :agent 进程使用，游戏进程不加载。 */
public final class NativeAgent {
    static {
        System.loadLibrary("netherlink_agent");
    }

    private NativeAgent() {}

    public static native String version();

    /** 本进程实际运行的 ABI（模拟器上用于确认宿主是否以 arm64 启动）。 */
    public static native String abi();
}
