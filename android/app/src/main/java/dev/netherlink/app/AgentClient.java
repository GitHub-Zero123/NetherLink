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
    }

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
    private boolean bound;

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
        if (bound) {
            bound = false;
            context.unbindService(this);
        }
    }

    public void call(Call call, Callback callback) {
        worker.execute(() -> {
            JSONObject result;
            IAgentService current = service;
            if (current == null) {
                result = error("agent_unavailable", "后台服务尚未就绪，请稍候");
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
        service = connected;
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

    private static JSONObject error(String code, String message) {
        try {
            return new JSONObject().put("ok", false).put("error", new JSONObject().put("code", code).put("message", message));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }
}
