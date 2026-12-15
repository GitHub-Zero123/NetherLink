package dev.netherlink.game;

import android.app.Activity;
import android.app.AppComponentFactory;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.os.Bundle;
import android.os.SystemClock;
import android.system.Os;

import org.json.JSONArray;

import java.io.File;
import java.lang.reflect.InvocationTargetException;

import dalvik.system.DexClassLoader;

/**
 * 游戏进程的入口：把 Manifest 中的 com.mojang.minecraftpe.MainActivity 实例化为
 * NlGameActivity（继承 dev 版 MainActivity 的薄子类）。
 *
 * 游戏类加载器 = [NetherLink 自己的 base.apk, dev 版 base.apk(+splits)]，父加载器为平台加载器，
 * 原生库搜索路径 = dev 版 nativeLibraryDir + 我们自己的 nativeLibraryDir。
 * dev 版的文件只读引用，不复制。
 */
public final class GameComponentFactory extends AppComponentFactory {
    private static ApplicationInfo self;

    // 一个进程只能托管一个游戏类加载器：引擎库被某个类加载器加载后，不能再被另一个加载。
    private static ClassLoader gameLoader;
    private static String gameLoaderKey;
    private static boolean crashHandlerInstalled;

    @Override
    public ClassLoader instantiateClassLoader(ClassLoader cl, ApplicationInfo info) {
        self = info;
        return super.instantiateClassLoader(cl, info);
    }

    @Override
    public Service instantiateService(ClassLoader cl, String className, Intent intent)
            throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        if (InertComponents.isInertService(className)) {
            return new InertComponents.InertService();
        }
        return super.instantiateService(cl, className, intent);
    }

    @Override
    public BroadcastReceiver instantiateReceiver(ClassLoader cl, String className, Intent intent)
            throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        if (InertComponents.isInertReceiver(className)) {
            return new InertComponents.InertReceiver();
        }
        return super.instantiateReceiver(cl, className, intent);
    }

    @Override
    public Activity instantiateActivity(ClassLoader cl, String className, Intent intent)
            throws InstantiationException, IllegalAccessException, ClassNotFoundException {
        if (!GameContract.DECLARED_ACTIVITY.equals(className)) {
            return super.instantiateActivity(cl, className, intent);
        }
        String sessionDir = intent == null ? null : intent.getStringExtra(GameContract.EXTRA_SESSION_DIR);
        Bootstrap.open(sessionDir, "app");
        installCrashRecorder();
        EmulatorWorkarounds.startWatchdog();
        Bootstrap.record("factory_entered", Bootstrap.detail("intent_action", intent == null ? null : intent.getAction()));
        try {
            return createGameActivity(cl, intent, sessionDir);
        } catch (Throwable error) {
            Throwable cause = error instanceof InvocationTargetException && error.getCause() != null ? error.getCause() : error;
            Bootstrap.record("factory_failed", Bootstrap.error(cause));
            throw new ClassNotFoundException("NetherLink: cannot create game activity", cause);
        }
    }

    private Activity createGameActivity(ClassLoader cl, Intent intent, String sessionDir) throws Exception {
        if (intent == null || sessionDir == null) {
            throw new IllegalStateException("Game activity must be started by the NetherLink launcher");
        }
        String runtimeApk = require(intent.getStringExtra(GameContract.EXTRA_RUNTIME_APK), "runtime apk");
        String libDir = require(intent.getStringExtra(GameContract.EXTRA_RUNTIME_LIB_DIR), "runtime lib dir");
        String[] splits = intent.getStringArrayExtra(GameContract.EXTRA_RUNTIME_SPLITS);
        if (splits == null) {
            splits = new String[0];
        }
        requireFile(new File(runtimeApk), "runtime apk");
        requireFile(new File(libDir, "libminecraftpe.so"), "libminecraftpe.so");
        for (String split : splits) {
            requireFile(new File(split), "runtime split apk");
        }

        // 第 3 项：在任何引擎代码加载之前写入进程环境
        Bundle env = intent.getBundleExtra(GameContract.EXTRA_ENV);
        JSONArray envKeys = new JSONArray();
        if (env != null) {
            for (String key : env.keySet()) {
                String value = env.getString(key);
                if (value != null) {
                    Os.setenv(key, value, true);
                    envKeys.put(key);
                }
            }
        }
        Bootstrap.record("env_applied", Bootstrap.detail("keys", envKeys));

        StringBuilder dexPath = new StringBuilder(self.sourceDir).append(File.pathSeparator).append(runtimeApk);
        for (String split : splits) {
            dexPath.append(File.pathSeparator).append(split);
        }
        String libraryPath = libDir + File.pathSeparator + self.nativeLibraryDir;
        String key = dexPath + "|" + libraryPath;

        if (gameLoader == null) {
            long started = SystemClock.uptimeMillis();
            gameLoader = new DexClassLoader(dexPath.toString(), null, libraryPath, cl.getParent());
            gameLoaderKey = key;
            Bootstrap.record("game_loader_created", Bootstrap.detail(
                    "dex_path", dexPath.toString(), "library_path", libraryPath,
                    "elapsed_ms", SystemClock.uptimeMillis() - started));
        } else if (!gameLoaderKey.equals(key)) {
            throw new IllegalStateException("This game process already hosts a different runtime; restart it first");
        }

        long started = SystemClock.uptimeMillis();
        Class<?> hostClass = gameLoader.loadClass(GameContract.HOST_ACTIVITY);
        hostClass.getMethod("configure", String.class, String[].class, String.class, String.class)
                .invoke(null, runtimeApk, splits, libDir, sessionDir);
        Bootstrap.record("host_class_loaded", Bootstrap.detail("elapsed_ms", SystemClock.uptimeMillis() - started,
                "engine_class_loader", String.valueOf(hostClass.getSuperclass().getClassLoader())));

        // 构造实例会触发 dev 版 MainActivity 的静态初始化：System.loadLibrary(c++_shared, fmod, minecraftpe ...)
        started = SystemClock.uptimeMillis();
        Activity activity = (Activity) hostClass.getDeclaredConstructor().newInstance();
        Bootstrap.record("activity_constructed", Bootstrap.detail(
                "elapsed_ms", SystemClock.uptimeMillis() - started,
                "mapped_libraries", Bootstrap.mappedLibraries(
                        "libminecraftpe.so", "libc++_shared.so", "libfmod.so", "libHttpClient.Android.so")));
        return activity;
    }

    private static void installCrashRecorder() {
        if (crashHandlerInstalled) {
            return;
        }
        crashHandlerInstalled = true;
        Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, error) -> {
            Bootstrap.record("uncaught_exception", Bootstrap.detail("thread", thread.getName(), "error", Bootstrap.error(error)));
            if (previous != null) {
                previous.uncaughtException(thread, error);
            }
        });
    }

    private static String require(String value, String what) {
        if (value == null || value.isEmpty()) {
            throw new IllegalStateException("Missing " + what + " in launch intent");
        }
        return value;
    }

    private static void requireFile(File file, String what) {
        if (!file.isFile()) {
            throw new IllegalStateException(what + " is not readable: " + file);
        }
    }
}
