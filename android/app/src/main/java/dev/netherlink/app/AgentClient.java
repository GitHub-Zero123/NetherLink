package dev.netherlink.app;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.RemoteException;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

import dev.netherlink.agent.AgentService;
import dev.netherlink.agent.IAgentListener;
import dev.netherlink.agent.IAgentService;

/**
 * 主界面与 :agent 的连接：绑定 AgentService，接收状态推送；操作在后台线程执行，结果回到主线程。
 * 界面只展示和转发操作，所有状态以 agent 为准。
 */
public final class AgentClient implements ServiceConnection {
    public interface Observer {
        void onState(JSONObject state);

        /** 绑定后台服务超时：message 说明原因与设备信息，供用户截图反馈。 */
        default void onUnavailable(String message) {}
    }

    // 后台服务正常几百毫秒内就能连上；超过这个时间仍未连上，按启动失败提示
    private static final long CONNECT_GRACE_MS = 8_000;

    public interface Callback {
        void onResult(JSONObject result);
    }

    public interface Call {
        String invoke(IAgentService service) throws RemoteException;
    }

    private final Context context;
    private final Observer observer;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private volatile IAgentService service;
    private final Object serviceLock = new Object();
    private boolean bound;
    private final Runnable connectCheck = this::checkConnected;

    private final IAgentListener.Stub listener = new IAgentListener.Stub() {
        @Override
        public void onStateChanged(String stateJson) {
            deliver(stateJson);
        }
    };

    public AgentClient(Context context, Observer observer) {
        this.context = context.getApplicationContext();
        this.observer = observer;
    }

    public void connect() {
        if (bound) {
            return;
        }
        AgentService.start(context, new Intent(AgentService.ACTION_START));
        bound = context.bindService(new Intent(context, AgentService.class), this, Context.BIND_AUTO_CREATE);
        main.postDelayed(connectCheck, CONNECT_GRACE_MS);
    }

    public void disconnect() {
        IAgentService current = service;
        if (current != null) {
            try {
                current.unregisterListener(listener);
            } catch (RemoteException ignored) {
                // agent 已经不在
            }
        }
        service = null;
        main.removeCallbacks(connectCheck);
        if (bound) {
            bound = false;
            context.unbindService(this);
        }
    }

    public void call(Call call, Callback callback) {
        worker.execute(() -> {
            JSONObject result;
            IAgentService current = awaitService();
            if (current == null) {
                result = error("agent_unavailable", unavailableMessage());
            } else {
                try {
                    String text = call.invoke(current);
                    result = text == null ? new JSONObject() : new JSONObject(text);
                } catch (RemoteException e) {
                    result = error("agent_unavailable", "后台服务连接中断");
                } catch (JSONException e) {
                    result = error("internal_error", "后台服务返回了无法解析的结果");
                }
            }
            JSONObject finalResult = result;
            if (callback != null) {
                main.post(() -> callback.onResult(finalResult));
            }
        });
    }

    @Override
    public void onServiceConnected(ComponentName name, IBinder binder) {
        IAgentService connected = IAgentService.Stub.asInterface(binder);
        synchronized (serviceLock) {
            service = connected;
            serviceLock.notifyAll();
        }
        worker.execute(() -> {
            try {
                connected.registerListener(listener);
                deliver(connected.getState());
            } catch (RemoteException ignored) {
                // 断开时 onServiceDisconnected 会处理
            }
        });
    }

    @Override
    public void onServiceDisconnected(ComponentName name) {
        service = null; // 系统会重启 agent 并再次回调 onServiceConnected
    }

    private void deliver(String stateJson) {
        try {
            JSONObject state = new JSONObject(stateJson);
            main.post(() -> observer.onState(state));
        } catch (JSONException ignored) {
            // 忽略损坏的快照
        }
    }

    /**
     * 正在连接（或重新连接）后台服务时先等它连上再调用，而不是直接失败：例如从扫码页返回时，界面在 onStart 里才重新绑定，
     * 扫码结果却紧接着就要配对。最多等 CONNECT_GRACE_MS；仍连不上时返回 null，由调用方报告原因。
     */
    private IAgentService awaitService() {
        long deadline = android.os.SystemClock.uptimeMillis() + CONNECT_GRACE_MS;
        synchronized (serviceLock) {
            while (service == null) {
                long remaining = deadline - android.os.SystemClock.uptimeMillis();
                if (remaining <= 0) {
                    break;
                }
                try {
                    serviceLock.wait(remaining);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            return service;
        }
    }

    private void checkConnected() {
        if (bound && service == null) {
            observer.onUnavailable(unavailableMessage());
        }
    }

    /** 后台服务没有连上：上次启动失败的原因（:agent 进程记录）与设备信息。 */
    private String unavailableMessage() {
        String failure = dev.netherlink.agent.AgentStartup.lastFailure(context);
        StringBuilder message = new StringBuilder("后台服务没有启动成功。");
        if (failure != null && !failure.isEmpty()) {
            String[] lines = failure.split("\n");
            message.append("\n原因：").append(lines[0]);
            for (int index = 1; index < Math.min(lines.length, 3); index++) {
                message.append("\n").append(lines[index].trim());
            }
        } else {
            message.append("\n可能被系统限制了后台运行：请在系统设置里允许 NetherLink 自启动、不限制电池，然后重新打开。");
        }
        message.append("\n设备：").append(dev.netherlink.agent.AgentStartup.deviceSummary());
        message.append("\n请把这段信息截图反馈。");
        return message.toString();
    }

    private static JSONObject error(String code, String message) {
        try {
            return new JSONObject().put("ok", false).put("error", new JSONObject().put("code", code).put("message", message));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }
}
