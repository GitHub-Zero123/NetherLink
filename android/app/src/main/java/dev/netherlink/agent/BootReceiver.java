package dev.netherlink.agent;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

/**
 * 开机、应用更新后拉起 agent，保证"每次会话零人工"：手机重启后自动恢复与电脑的关联。
 * 开机广播属于允许从后台启动前台服务的豁免场景。部分厂商还需要用户在系统设置中允许自启动，
 * 由就绪条件提示（design.md §7）。
 */
public final class BootReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        String action = intent == null ? null : intent.getAction();
        if (Intent.ACTION_BOOT_COMPLETED.equals(action) || Intent.ACTION_MY_PACKAGE_REPLACED.equals(action)) {
            Log.i("NetherLink", "agent autostart: " + action);
            AgentPrefs.markBootSeen(context);
            AgentService.start(context, new Intent(AgentService.ACTION_START));
        }
    }
}
