package dev.netherlink.game;

/** 启动器（主进程）与游戏进程之间的约定。只依赖平台类，两个类加载器都会加载它。 */
public final class GameContract {
    private GameContract() {}

    /** Manifest 中声明的游戏 Activity 类名，必须与 dev 版一致。 */
    public static final String DECLARED_ACTIVITY = "com.mojang.minecraftpe.MainActivity";
    /** 实际实例化的薄子类，位于游戏类加载器中。 */
    public static final String HOST_ACTIVITY = "dev.netherlink.game.NlGameActivity";

    /** 会话 ID：游戏进程向 agent 登记（IAgentService.attachGame）时使用。 */
    public static final String EXTRA_SESSION_ID = "dev.netherlink.extra.SESSION_ID";
    public static final String EXTRA_SESSION_DIR = "dev.netherlink.extra.SESSION_DIR";
    public static final String EXTRA_RUNTIME_APK = "dev.netherlink.extra.RUNTIME_APK";
    public static final String EXTRA_RUNTIME_SPLITS = "dev.netherlink.extra.RUNTIME_SPLITS";
    public static final String EXTRA_RUNTIME_LIB_DIR = "dev.netherlink.extra.RUNTIME_LIB_DIR";
    public static final String EXTRA_RUNTIME_VERSION_CODE = "dev.netherlink.extra.RUNTIME_VERSION_CODE";
    /** dev 版 MainActivity 的主题资源 ID（来自 dev 版的资源表，经 ResourcesLoader 后可解析）。 */
    public static final String EXTRA_RUNTIME_THEME = "dev.netherlink.extra.RUNTIME_THEME";
    /** 离线世界的 ID（目录名）与显示名。 */
    public static final String EXTRA_WORLD_ID = "dev.netherlink.extra.WORLD_ID";
    public static final String EXTRA_WORLD_NAME = "dev.netherlink.extra.WORLD_NAME";
    public static final String DEFAULT_WORLD_ID = "netherlink_test";
    public static final String DEFAULT_WORLD_NAME = "NetherLink Test";
    /** 仅 debug：进世界后 execfile 的脚本路径（全局变量 OUT 为结果文件路径 = 脚本路径 + ".json"）。 */
    public static final String EXTRA_DEBUG_SCRIPT = "dev.netherlink.extra.DEBUG_SCRIPT";
    /** 游戏内运行时（_netherlink）连接的本机回环端口与会话令牌；端口为 0 表示不安装。M1 起由 agent 提供。 */
    public static final String EXTRA_RUNTIME_PORT = "dev.netherlink.extra.RUNTIME_PORT";
    public static final String EXTRA_RUNTIME_TOKEN = "dev.netherlink.extra.RUNTIME_TOKEN";
    /** Bundle<String,String>：在加载 libminecraftpe.so 之前通过 Os.setenv 写入进程环境。 */
    public static final String EXTRA_ENV = "dev.netherlink.extra.ENV";

    /** dev 版 MainActivity.onCreate 读取这个 extra 并交给 nativeLaunchCommand。 */
    public static final String EXTRA_ENGINE_PARAMS = "params";
}
