package dev.netherlink.app;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import dev.netherlink.R;
import dev.netherlink.app.ui.Palette;
import dev.netherlink.app.ui.Ui;

/** 诊断信息：当前游戏会话的时间线、后台服务与链路的细节，可复制完整状态用于排查。 */
public final class DiagnosticsActivity extends NlActivity implements AgentClient.Observer {
    private Ui ui;
    private AgentClient client;
    private JSONObject state;
    private LinearLayout sessionCard;
    private LinearLayout timelineCard;
    private LinearLayout agentCard;
    private String key;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        ui = new Ui(this, Palette.of(this));
        Screens.applyWindow(this, ui.palette);
        setContentView(buildLayout());
        client = new AgentClient(this, this);
    }

    @Override
    protected void onStart() {
        super.onStart();
        client.connect();
    }

    @Override
    protected void onStop() {
        client.disconnect();
        super.onStop();
    }

    private View buildLayout() {
        LinearLayout root = ui.column();
        root.setBackgroundColor(ui.palette.background);
        LinearLayout bar = ui.row();
        bar.setPadding(ui.dp(4), ui.dp(8), ui.dp(8), ui.dp(4));
        bar.addView(ui.iconButton(R.drawable.ic_arrow_left, "返回", v -> finish()));
        bar.addView(ui.text("诊断信息", 22, ui.palette.text, true), ui.start(Ui.weight(), 4));
        bar.addView(ui.iconButton(R.drawable.ic_copy, "复制完整状态", v -> copyState()));
        root.addView(bar, Ui.fill());

        ScrollView scroll = new ScrollView(this);
        LinearLayout body = ui.column();
        body.setPadding(ui.dp(16), ui.dp(8), ui.dp(16), ui.dp(24));
        body.setClipToPadding(false); // 卡片阴影会超出内容区，不能按内边距裁剪
        sessionCard = ui.card();
        timelineCard = ui.card();
        agentCard = ui.card();
        body.addView(sessionCard, Ui.fill());
        body.addView(timelineCard, ui.top(Ui.fill(), 12));
        body.addView(agentCard, ui.top(Ui.fill(), 12));
        scroll.addView(body);
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        return root;
    }

    @Override
    public void onState(JSONObject next) {
        state = next;
        JSONObject game = next.optJSONObject("game");
        JSONObject link = next.optJSONObject("link");
        JSONObject agent = next.optJSONObject("agent");
        String nextKey = (game != null ? game.toString() : "") + (link != null ? link.optString("state") + link.optInt("attempts") : "")
                + (agent != null ? agent.optInt("pid") : 0);
        if (nextKey.equals(key)) {
            return;
        }
        key = nextKey;
        renderSession(game);
        renderTimeline(game);
        renderAgent(agent, link, next.optJSONObject("runtime_hub"));
    }

    private void renderSession(JSONObject game) {
        sessionCard.removeAllViews();
        sessionCard.addView(ui.title("游戏会话"));
        if (game == null || game.optString("session", "").isEmpty()) {
            sessionCard.addView(ui.caption("还没有启动过游戏"), ui.top(Ui.fill(), 10));
            sessionCard.addView(testLaunchRow(game), ui.top(Ui.fill(), 14));
            return;
        }
        sessionCard.addView(kv("会话", game.optString("session")), ui.top(Ui.fill(), 10));
        sessionCard.addView(kv("阶段", Format.phase(game.optString("phase"))));
        sessionCard.addView(kv("进程", game.optInt("pid") > 0 ? String.valueOf(game.optInt("pid")) : "—"));
        sessionCard.addView(kv("世界", game.optString("world_name", "—")));
        sessionCard.addView(kv("进入世界次数", String.valueOf(game.optInt("world_epoch"))));
        sessionCard.addView(kv("登记次数", String.valueOf(game.optInt("attaches"))));
        JSONObject exit = game.optJSONObject("exit");
        if (exit != null) {
            String reason = Format.exitReason(exit);
            String system = exit.optString("system_reason", "");
            sessionCard.addView(kv("结束原因", system.isEmpty() ? reason : reason + "（" + system + "）"));
        }
        sessionCard.addView(testLaunchRow(game), ui.top(Ui.fill(), 14));
    }

    /**
     * 手动测试 AI 路线：与 PC 的 nlk launch 走同一实现（宿主内加载 dev 版、跳过登录、离线进测试世界）。
     * 自己玩、测已发布的 Mod 请用主页的"开发者调试"。
     */
    private View testLaunchRow(JSONObject game) {
        String phase = game != null ? game.optString("phase", "none") : "none";
        boolean live = "launching".equals(phase) || "loading".equals(phase) || "in_world".equals(phase) || "reattaching".equals(phase);
        LinearLayout row = ui.row();
        TextView note = ui.caption(live ? "AI 路线会话进行中" : "按 AI 路线启动：离线进入测试世界，不登录");
        note.setTextColor(ui.palette.textTertiary);
        row.addView(note, Ui.weight());
        TextView button = live
                ? ui.button("停止", Ui.ButtonStyle.OUTLINED, v -> client.call(service -> service.stopGame(), result -> {}))
                : ui.button("测试 AI 启动", Ui.ButtonStyle.TONAL, v -> client.call(service -> service.launchGame("{}"), result -> {
                    if (!result.optBoolean("ok")) {
                        JSONObject error = result.optJSONObject("error");
                        android.widget.Toast.makeText(this, error != null ? error.optString("message") : "无法启动",
                                android.widget.Toast.LENGTH_LONG).show();
                    }
                }));
        row.addView(button, ui.start(Ui.wrap(), 12));
        return row;
    }

    private void renderTimeline(JSONObject game) {
        timelineCard.removeAllViews();
        timelineCard.addView(ui.title("时间线"));
        JSONArray events = game != null ? game.optJSONArray("events") : null;
        if (events == null || events.length() == 0) {
            timelineCard.addView(ui.caption("暂无事件"), ui.top(Ui.fill(), 10));
            return;
        }
        LinearLayout list = ui.column();
        for (int index = events.length() - 1; index >= 0; index--) {
            JSONObject event = events.optJSONObject(index);
            if (event == null || HIDDEN_STAGES.contains(event.optString("stage"))) {
                continue;
            }
            String stage = event.optString("stage");
            LinearLayout row = ui.row();
            row.setGravity(Gravity.TOP);
            row.setPadding(0, ui.dp(10), 0, ui.dp(10));
            TextView time = ui.text(Format.clock(event.optLong("t")), 13, ui.palette.textTertiary, false);
            time.setFontFeatureSettings("tnum"); // 等宽数字，时间列对齐
            row.addView(time, new LinearLayout.LayoutParams(ui.dp(72), ViewGroup.LayoutParams.WRAP_CONTENT));
            int color = stageColor(stage);
            View dot = ui.dot(color, 8);
            LinearLayout.LayoutParams dotParams = new LinearLayout.LayoutParams(ui.dp(8), ui.dp(8));
            dotParams.topMargin = ui.dp(5);
            row.addView(dot, dotParams);
            LinearLayout texts = ui.column();
            texts.addView(ui.text(Format.stage(stage), 15, ui.palette.text, false));
            JSONObject detail = event.optJSONObject("detail");
            if (detail != null && detail.length() > 0) {
                TextView detailView = ui.caption(summarize(detail));
                detailView.setMaxLines(2);
                texts.addView(detailView, ui.top(Ui.fill(), 3));
            }
            row.addView(texts, ui.start(Ui.weight(), 12));
            list.addView(row, Ui.fill());
        }
        timelineCard.addView(list, ui.top(Ui.fill(), 6));
    }

    private void renderAgent(JSONObject agent, JSONObject link, JSONObject hub) {
        agentCard.removeAllViews();
        agentCard.addView(ui.title("后台服务"));
        if (agent != null) {
            agentCard.addView(kv("版本", agent.optString("version") + " · " + agent.optString("abi")), ui.top(Ui.fill(), 10));
            agentCard.addView(kv("进程", String.valueOf(agent.optInt("pid"))));
            agentCard.addView(kv("运行时端口", String.valueOf(agent.optInt("runtime_port"))));
            agentCard.addView(kv("运行时连接", hub != null && hub.optBoolean("connected") ? "已连接" : "未连接"));
        }
        if (link != null) {
            agentCard.addView(kv("电脑链路", Format.linkState(link.optString("state"))));
            if (link.optBoolean("configured")) {
                agentCard.addView(kv("电脑地址", link.optString("endpoint").replace("nl+tcp://", "")));
                agentCard.addView(kv("拨号次数", link.optInt("attempts") + " 次，连上 " + link.optInt("connects") + " 次"));
            }
            JSONObject error = link.optJSONObject("last_error");
            if (error != null) {
                agentCard.addView(kv("最近错误", error.optString("message")));
            }
        }
    }

    private LinearLayout kv(String label, String value) {
        LinearLayout row = ui.row();
        row.setGravity(Gravity.TOP);
        row.setPadding(0, ui.dp(6), 0, ui.dp(6));
        TextView labelView = ui.text(label, 14, ui.palette.textSecondary, false);
        row.addView(labelView, new LinearLayout.LayoutParams(ui.dp(108), ViewGroup.LayoutParams.WRAP_CONTENT));
        TextView valueView = ui.text(value, 14, ui.palette.text, false);
        valueView.setTextIsSelectable(true);
        row.addView(valueView, Ui.weight());
        return row;
    }

    private int stageColor(String stage) {
        Palette p = ui.palette;
        switch (stage) {
            case "offline_world_entered":
            case "game_attached":
            case "agent_attached":
                return p.success;
            case "exited":
            case "agent_lost":
            case "offline_launch_failed":
                return p.danger;
            case "agent_restarted":
            case "agent_disconnected":
            case "launch_slow":
                return p.warning;
            default:
                return p.outline;
        }
    }

    private static String summarize(JSONObject detail) {
        if (detail.has("message")) {
            return detail.optString("message") + (detail.has("system_reason") ? " · " + detail.optString("system_reason") : "");
        }
        // 键值对：只展示简单值，跳过嵌套结构
        StringBuilder text = new StringBuilder();
        for (java.util.Iterator<String> keys = detail.keys(); keys.hasNext(); ) {
            String name = keys.next();
            Object value = detail.opt(name);
            if (value instanceof JSONObject || value instanceof JSONArray) {
                continue;
            }
            if (text.length() > 0) {
                text.append(" · ");
            }
            text.append(name.replace('_', ' ')).append(' ').append(value);
        }
        String result = text.toString();
        return result.length() > 120 ? result.substring(0, 120) + "…" : result;
    }

    /** 时间线中不展示的技术细节（完整记录仍在 agent 的状态与会话目录中）。 */
    private static final java.util.Set<String> HIDDEN_STAGES = new java.util.HashSet<>(java.util.Arrays.asList(
            "agent_attached", "agent_reattached", "on_start", "on_stop", "on_create_enter", "on_create_exit",
            "attach_base_context", "resources_attached", "offline_launcher_ready", "on_destroy"));

    private void copyState() {
        if (state == null) {
            return;
        }
        String text;
        try {
            text = state.toString(2);
        } catch (JSONException e) {
            text = state.toString();
        }
        ClipboardManager clipboard = getSystemService(ClipboardManager.class);
        clipboard.setPrimaryClip(ClipData.newPlainText("NetherLink 状态", text));
        Toast.makeText(this, "已复制完整状态", Toast.LENGTH_SHORT).show();
    }
}
