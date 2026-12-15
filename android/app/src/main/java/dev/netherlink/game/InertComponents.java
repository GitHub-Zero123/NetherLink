package dev.netherlink.game;

import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
import android.util.Log;

/**
 * dev 版 SDK 会校验宿主 Manifest 是否声明了某些组件（例如网易推送的 PushService），
 * 校验失败就结束游戏。宿主按 dev 版声明这些组件，但由 GameComponentFactory 实例化为这里的空实现：
 * 推送等能力对自动化测试没有用处，也不应在测试机上运行。
 */
public final class InertComponents {
    private InertComponents() {}

    /** Manifest 中按 dev 版原名声明、实际以空实现运行的组件。 */
    public static boolean isInertService(String className) {
        return "com.netease.pushservice.PushService".equals(className);
    }

    public static boolean isInertReceiver(String className) {
        return "com.mojang.minecraftpe.mcPushClientReceiver".equals(className);
    }

    public static final class InertService extends Service {
        @Override
        public int onStartCommand(Intent intent, int flags, int startId) {
            Log.i(Bootstrap.TAG, "inert service ignored start: " + intent);
            stopSelf(startId);
            return START_NOT_STICKY;
        }

        @Override
        public IBinder onBind(Intent intent) {
            Log.i(Bootstrap.TAG, "inert service ignored bind: " + intent);
            return null;
        }
    }

    public static final class InertReceiver extends BroadcastReceiver {
        @Override
        public void onReceive(Context context, Intent intent) {
            Log.i(Bootstrap.TAG, "inert receiver ignored: " + intent);
        }
    }
}
