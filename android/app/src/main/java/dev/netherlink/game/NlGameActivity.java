package dev.netherlink.game;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.res.loader.ResourcesLoader;
import android.content.res.loader.ResourcesProvider;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;

import java.io.File;
import java.io.IOException;

/**
 * 继承 dev 版 MainActivity 的薄子类，只做这些事：
 * 1. 让 Activity 的资源与主题来自 dev 版 APK（ResourcesLoader，API 30+；主题 ID 读自 dev 版 Manifest）；
 * 2. getClassLoader 返回游戏类加载器；
 * 3. 跳过网易 SDK 初始化与登录（unisdkInit），改为引擎就绪后经 Python 桥离线进世界（OfflineLauncher）；
 * 4. 不注册 dev 版的移动网络提醒（见 registerReceiver）；
 * 5. 记录生命周期证据。
 * 除 unisdkInit 外，不改写任何 native 回调的行为（setRuntimeMsg、tick 只观察后交还父类）。
 *
 * 本类只在游戏类加载器中使用；编译时依赖 engine-contract 中的空声明。
 */
public class NlGameActivity extends com.mojang.minecraftpe.MainActivity {
    private static String runtimeApk;
    private static String[] runtimeSplits = new String[0];
    private static String runtimeLibDir;
    private static String sessionDir;

    /** dev 版在 onResume 注册、onPause 注销的网络监听：Wi-Fi 断开且有移动网络时弹"正在使用移动网络"提醒。 */
    private static final String NETWORK_NAG = "com.mojang.minecraftpe.mcNetWorkStateReceiver";

    private OfflineLauncher launcher;
    private AgentLink agentLink;
    private BroadcastReceiver suppressedReceiver;

    /** 由 GameComponentFactory 在构造实例前通过反射调用。 */
    public static void configure(String apk, String[] splits, String libDir, String session) {
        runtimeApk = apk;
        runtimeSplits = splits == null ? new String[0] : splits;
        runtimeLibDir = libDir;
        sessionDir = session;
        Bootstrap.open(session, "game");
    }

    @Override
    protected void attachBaseContext(Context base) {
        Bootstrap.record("attach_base_context");
        try {
            Context context = base.createConfigurationContext(base.getResources().getConfiguration());
            ResourcesLoader loader = new ResourcesLoader();
            addApk(loader, runtimeApk);
            for (String split : runtimeSplits) {
                addApk(loader, split);
            }
            context.getResources().addLoaders(loader);
            // dev 版部分代码通过 Application 的 Resources 读取自身资源（如 SetImageBitMap -> openRawResource）。
            // :game 进程的 Application 只服务游戏，同样挂上 dev 版资源。
            boolean applicationAttached = false;
            Context application = base.getApplicationContext();
            if (application != null) {
                application.getResources().addLoaders(loader);
                applicationAttached = true;
            }
            super.attachBaseContext(context);
            Bootstrap.record("resources_attached", Bootstrap.detail("apk", runtimeApk, "splits", runtimeSplits.length,
                    "application_resources", applicationAttached));
        } catch (IOException | RuntimeException error) {
            Bootstrap.record("resources_failed", Bootstrap.error(error));
            throw new IllegalStateException("NetherLink: cannot attach runtime resources", error);
        }
    }

    private static void addApk(ResourcesLoader loader, String path) throws IOException {
        try (ParcelFileDescriptor fd = ParcelFileDescriptor.open(new File(path), ParcelFileDescriptor.MODE_READ_ONLY)) {
            loader.addProvider(ResourcesProvider.loadFromApk(fd));
        }
    }

    @Override
    public ClassLoader getClassLoader() {
        return NlGameActivity.class.getClassLoader();
    }

    @Override
    public void onCreate(Bundle state) {
        int theme = getIntent().getIntExtra(GameContract.EXTRA_RUNTIME_THEME, 0);
        Bootstrap.record("on_create_enter", Bootstrap.detail(
                "has_params", getIntent().hasExtra(GameContract.EXTRA_ENGINE_PARAMS),
                "theme", "0x" + Integer.toHexString(theme)));
        if (theme != 0) {
            // GameActivity 继承 AppCompatActivity，必须在 super.onCreate 之前换成 dev 版声明的 AppCompat 主题
            setTheme(theme);
        }
        try {
            super.onCreate(state);
        } catch (RuntimeException | Error error) {
            Bootstrap.record("on_create_failed", Bootstrap.error(error));
            throw error;
        }
        Bootstrap.record("on_create_exit", Bootstrap.detail("finishing", isFinishing()));
        try {
            String worldId = getIntent().getStringExtra(GameContract.EXTRA_WORLD_ID);
            String worldName = getIntent().getStringExtra(GameContract.EXTRA_WORLD_NAME);
            launcher = OfflineLauncher.create(new File(runtimeLibDir, "libminecraftpe.so").getAbsolutePath(),
                    new File[]{getExternalFilesDir(null), getFilesDir()}, new File(sessionDir),
                    new File(getFilesDir(), "nl/sync/packs.json"),
                    worldId != null ? worldId : GameContract.DEFAULT_WORLD_ID,
                    worldName != null ? worldName : GameContract.DEFAULT_WORLD_NAME,
                    getIntent().getStringExtra(GameContract.EXTRA_DEBUG_SCRIPT),
                    getIntent().getIntExtra(GameContract.EXTRA_RUNTIME_PORT, 0),
                    getIntent().getStringExtra(GameContract.EXTRA_RUNTIME_TOKEN));
            Bootstrap.record("offline_launcher_ready", Bootstrap.detail(
                    "external_root", String.valueOf(getExternalFilesDir(null)), "internal_root", getFilesDir().getAbsolutePath(),
                    "debug_script", String.valueOf(getIntent().getStringExtra(GameContract.EXTRA_DEBUG_SCRIPT))));
        } catch (Exception error) {
            Bootstrap.record("offline_launcher_failed", Bootstrap.error(error));
        }
        // 绑定 agent：游戏与 agent 同生共死（见 AgentLink）。证据同时转发给 agent。
        String sessionId = getIntent().getStringExtra(GameContract.EXTRA_SESSION_ID);
        if (sessionId == null) {
            sessionId = new File(sessionDir).getName();
        }
        agentLink = new AgentLink(this, sessionId, (port, token) -> {
            OfflineLauncher current = launcher;
            if (current != null) {
                current.retarget(port, token);
            }
        });
        Bootstrap.setSink(agentLink::report);
        agentLink.bind();
    }

    /**
     * 不注册移动网络提醒。它用 onReceive 收到的 Context 弹 AlertDialog，而本类的 base context 是带 dev 版资源的
     * 配置 Context（见 attachBaseContext），不是 Activity，没有窗口令牌：一弹就抛 BadTokenException，整个游戏进程崩溃
     * （模拟器的虚拟 Wi-Fi 偶尔掉线就会触发）。这个提醒对 AI 驱动没有意义，弹出来还会挡住游戏，所以直接不注册。
     * 其他监听原样交给父类。
     */
    @Override
    public Intent registerReceiver(BroadcastReceiver receiver, IntentFilter filter) {
        if (receiver != null && NETWORK_NAG.equals(receiver.getClass().getName())) {
            if (suppressedReceiver == null) {
                Bootstrap.record("network_nag_suppressed");
            }
            suppressedReceiver = receiver;
            return null;
        }
        return super.registerReceiver(receiver, filter);
    }

    @Override
    public void unregisterReceiver(BroadcastReceiver receiver) {
        if (receiver != null && receiver == suppressedReceiver) {
            return; // 从未注册：交给父类会抛 IllegalArgumentException
        }
        super.unregisterReceiver(receiver);
    }

    /** 跳过网易 SDK 初始化：它会进入用户协议与账号登录，自动化测试不需要也不能依赖它。 */
    @Override
    public boolean unisdkInit() {
        Bootstrap.record("unisdk_init_skipped");
        return true;
    }

    @Override
    public void setRuntimeMsg(String message) {
        OfflineLauncher current = launcher;
        if (current != null) {
            current.onRuntimeMessage(message);
        }
        super.setRuntimeMsg(message);
    }

    @Override
    public void tick() {
        super.tick();
        OfflineLauncher current = launcher;
        if (current != null) {
            current.tick(this);
        }
    }

    @Override
    protected void onStart() {
        Bootstrap.record("on_start");
        super.onStart();
    }

    @Override
    protected void onResume() {
        Bootstrap.record("on_resume");
        super.onResume();
    }

    @Override
    protected void onPause() {
        Bootstrap.record("on_pause");
        super.onPause();
    }

    @Override
    protected void onStop() {
        Bootstrap.record("on_stop");
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        Bootstrap.record("on_destroy", Bootstrap.detail("finishing", isFinishing()));
        if (isFinishing() && agentLink != null) {
            agentLink.unbind();
        }
        super.onDestroy();
    }
}
