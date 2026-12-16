package dev.netherlink.agent;

import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.util.Log;

/** 组件启用状态就是用户的选择。默认禁用，不从旧版的广播记录或手动确认推断授权。 */
public final class BootReceiver extends BroadcastReceiver {
    public static boolean isEnabled(Context context) {
        return context.getPackageManager().getComponentEnabledSetting(new ComponentName(context, BootReceiver.class))
                == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
    }

    public static void setEnabled(Context context, boolean enabled) {
        // 在工作线程同步落盘，避免用户切换后马上重启时丢失选择。
        int flags = PackageManager.DONT_KILL_APP;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            flags |= PackageManager.SYNCHRONOUS;
        }
        context.getPackageManager().setComponentEnabledSetting(new ComponentName(context, BootReceiver.class),
                enabled ? PackageManager.COMPONENT_ENABLED_STATE_ENABLED : PackageManager.COMPONENT_ENABLED_STATE_DEFAULT,
                flags);
    }

    @Override
    public void onReceive(Context context, Intent intent) {
        String action = intent == null ? null : intent.getAction();
        if (!Intent.ACTION_BOOT_COMPLETED.equals(action) && !Intent.ACTION_MY_PACKAGE_REPLACED.equals(action)) {
            return;
        }
        if (!isEnabled(context) || !AgentController.hasSavedPc(context)) {
            return;
        }
        try {
            Log.i("NetherLink", "agent autostart: " + action);
            AgentService.start(context, new Intent(AgentService.ACTION_START));
        } catch (IllegalStateException | SecurityException error) {
            Log.w("NetherLink", "Cannot auto-connect; open NetherLink to retry", error);
        }
    }
}
