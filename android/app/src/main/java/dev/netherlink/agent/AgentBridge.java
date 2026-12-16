package dev.netherlink.agent;

import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

/**
 * 原生 agent 回调 Java 的入口（由 libnetherlink_agent 在 JNI_OnLoad 时缓存）：PC 经链路发来的、
 * 需要 Java 处理的请求（game.launch、game.stop）。在原生 io 线程上调用，必须立即返回：
 * 实际工作交给 AgentController 的 control 线程，完成后经 NativeAgent.completeRequest 回复。
 */
final class AgentBridge {
    private static final String TAG = "NetherLink";

    private AgentBridge() {}

    @SuppressWarnings("unused") // 由原生代码调用
    static void onPcRequest(long id, String method, String paramsJson) {
        AgentController controller = AgentController.peek();
        if (controller == null) {
            NativeAgent.completeRequest(id, AgentController.failure("internal_error", "agent 尚未就绪").toString());
            return;
        }
        JSONObject params;
        try {
            params = paramsJson == null || paramsJson.isEmpty() ? new JSONObject() : new JSONObject(paramsJson);
        } catch (JSONException e) {
            NativeAgent.completeRequest(id, AgentController.failure("invalid_argument", "params 必须是 JSON 对象").toString());
            return;
        }
        Log.i(TAG, "pc_request " + method + " " + params);
        controller.handlePcRequest(id, method, params);
    }

    /**
     * 原生 agent 的通知（原生 io 线程上调用，立即返回）：
     * runtime.world {in_world, level_id}（游戏内运行时）、sync.progress（PC 同步 Mod 的进度，显示提示悬浮窗）。
     */
    @SuppressWarnings("unused") // 由原生代码调用
    static void onRuntimeEvent(String method, String paramsJson) {
        AgentController controller = AgentController.peek();
        if (controller == null) {
            return;
        }
        if ("sync.progress".equals(method)) {
            try {
                SyncOverlay.onEvent(controller.appContext(), new JSONObject(paramsJson));
            } catch (JSONException e) {
                Log.w(TAG, "bad sync event " + paramsJson);
            }
            return;
        }
        if (!"runtime.world".equals(method)) {
            return;
        }
        try {
            JSONObject params = new JSONObject(paramsJson);
            controller.onRuntimeWorld(params.optBoolean("in_world"), params.optString("level_id", null));
        } catch (JSONException e) {
            Log.w(TAG, "bad runtime event " + paramsJson);
        }
    }
}
