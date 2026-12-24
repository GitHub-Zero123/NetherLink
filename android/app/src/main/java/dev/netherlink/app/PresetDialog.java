package dev.netherlink.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.text.InputFilter;
import android.text.InputType;
import android.view.DragEvent;
import android.view.Gravity;
import android.view.View;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.Collections;
import java.util.HashMap;
import java.util.Map;

import dev.netherlink.agent.ConnectionPresets;
import dev.netherlink.agent.ConnectionPresets.Item;
import dev.netherlink.app.ui.Ui;

/** 编辑副本。仅点保存时提交整份配置，取消不会改变连接。 */
final class PresetDialog {
    private final Activity activity;
    private final Ui ui;
    private final AgentClient client;
    private final ConnectionPresets data;
    private final LinearLayout list;
    private final String active;
    private final JSONArray discovered;
    private final Map<String, String> tests = new HashMap<>();
    private AlertDialog dialog;

    PresetDialog(Activity activity, Ui ui, AgentClient client, ConnectionPresets data, JSONObject link) {
        this.activity = activity;
        this.ui = ui;
        this.client = client;
        this.data = data;
        active = "online".equals(link.optString("state")) ? link.optString("endpoint") : "";
        discovered = link.optJSONArray("discovered");
        list = ui.column();
        list.setPadding(ui.dp(18), ui.dp(14), ui.dp(18), ui.dp(6));
    }

    void show() {
        ScrollView scroll = new ScrollView(activity);
        scroll.addView(list);
        dialog = new AlertDialog.Builder(activity).setTitle("连接预设").setView(scroll)
                .setNegativeButton("取消", null).setPositiveButton("保存", null).create();
        render();
        dialog.show();
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> save());
    }

    private void message(String text) {
        Toast.makeText(activity, text, Toast.LENGTH_SHORT).show();
    }

    private void render() {
        list.removeAllViews();
        boolean auto = ConnectionPresets.AUTO.equals(data.selection);
        list.addView(ui.segmented(new String[]{"自动选择", "手动指定"}, auto ? 0 : 1, index -> {
            if (index == 0) data.selection = ConnectionPresets.AUTO;
            else {
                Item current = data.find(active);
                if (current != null && current.enabled) data.selection = active;
                else for (Item item : data.items) if (item.enabled) { data.selection = item.uri; break; }
                if (ConnectionPresets.AUTO.equals(data.selection)) message("请先启用一个预设");
            }
            render();
        }));
        list.addView(ui.caption(auto ? "长按拖动排序，点地址可固定连接。点 ⋯ 编辑或测速。"
                : "点选一个预设。断线后只重试该地址。"), ui.top(Ui.fill(), 12));
        for (Item item : data.items) addRow(item);
        list.addView(ui.button("＋ 添加预设", Ui.ButtonStyle.TONAL, v -> edit(null, "")), ui.top(Ui.fill(), 12));
        if (discovered != null) {
            for (int i = 0; i < discovered.length(); i++) {
                String uri = discovered.optString(i);
                if (data.find(uri) == null && uri.startsWith("nl+tcp://"))
                    list.addView(ui.button("添加发现的地址  " + uri.substring(9), Ui.ButtonStyle.TEXT, v -> edit(null, uri)));
            }
        }
    }

    private void addRow(Item item) {
        boolean selected = item.uri.equals(data.selection);
        LinearLayout row = ui.row();
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(ui.dp(10), ui.dp(12), ui.dp(4), ui.dp(12));
        row.setBackground(ui.rounded(selected ? ui.palette.accentContainer : ui.palette.surfaceHigh, 14));
        TextView number = ui.label(selected ? "✓" : String.valueOf(data.items.indexOf(item) + 1));
        number.setGravity(Gravity.CENTER);
        row.addView(number, new LinearLayout.LayoutParams(ui.dp(26), ui.dp(40)));
        LinearLayout info = ui.column();
        String name = item.name.isEmpty() && !item.usb() ? "网络地址" : item.title();
        info.addView(ui.text(name, 16, ui.palette.text, true));
        info.addView(ui.caption(item.address()));
        String status = !item.enabled ? "已停用" : active.equals(item.uri) ? "正在使用" : "";
        if (tests.containsKey(item.uri)) status += (status.isEmpty() ? "" : " · ") + tests.get(item.uri);
        if (!status.isEmpty()) info.addView(ui.text(status, 13, active.equals(item.uri) ? ui.palette.success : ui.palette.textSecondary, false));
        row.addView(info, Ui.weight());
        TextView more = ui.text("⋯", 22, ui.palette.accent, true);
        more.setGravity(Gravity.CENTER);
        more.setContentDescription("管理 " + item.title());
        more.setOnClickListener(v -> actions(item));
        row.addView(more, new LinearLayout.LayoutParams(ui.dp(48), ui.dp(48)));
        row.setOnClickListener(v -> {
            if (!item.enabled) { actions(item); return; }
            data.selection = item.uri;
            render();
        });
        row.setOnLongClickListener(v -> v.startDragAndDrop(ClipData.newPlainText("preset", ""),
                new View.DragShadowBuilder(v), item, 0));
        row.setOnDragListener((v, event) -> {
            if (!(event.getLocalState() instanceof Item source) || !data.items.contains(source)) return false;
            switch (event.getAction()) {
                case DragEvent.ACTION_DRAG_ENTERED: v.setAlpha(0.55f); break;
                case DragEvent.ACTION_DRAG_EXITED:
                case DragEvent.ACTION_DRAG_ENDED: v.setAlpha(1f); break;
                case DragEvent.ACTION_DROP:
                    int to = data.items.indexOf(item);
                    if (to >= 0 && item != source) {
                        data.items.remove(source);
                        data.items.add(to, source);
                        render();
                    }
                    break;
            }
            return true;
        });
        list.addView(row, ui.top(Ui.fill(), 10));
    }

    private void actions(Item item) {
        int index = data.items.indexOf(item);
        java.util.ArrayList<String> actions = new java.util.ArrayList<>();
        Collections.addAll(actions, "测试连接", "编辑", item.enabled ? "停用" : "启用");
        if (index > 0) actions.add("上移");
        if (index + 1 < data.items.size()) actions.add("下移");
        actions.add("删除");
        new AlertDialog.Builder(activity).setTitle(item.title())
                .setItems(actions.toArray(new String[0]), (d, which) -> {
                    switch (actions.get(which)) {
                        case "测试连接": test(item); return;
                        case "编辑": edit(item, item.uri); return;
                        case "上移": Collections.swap(data.items, index, index - 1); break;
                        case "下移": Collections.swap(data.items, index, index + 1); break;
                        case "删除": data.items.remove(item); break;
                        default: item.enabled = !item.enabled;
                    }
                    if (item.uri.equals(data.selection) && (!item.enabled || !data.items.contains(item)))
                        data.selection = ConnectionPresets.AUTO;
                    render();
                }).show();
    }

    private void test(Item item) {
        if ("测试中…".equals(tests.get(item.uri))) return;
        tests.put(item.uri, "测试中…");
        render();
        client.call(service -> service.testRoute(item.uri), result -> {
            if (!dialog.isShowing()) return;
            int ms = result.optInt("ms", -1);
            tests.put(item.uri, ms >= 0 ? "验证通过 · " + ms + " ms" : "不可达或身份不匹配");
            render();
        });
    }

    private EditText input(LinearLayout form, String hint, String value, int type, int max) {
        EditText edit = new EditText(activity);
        edit.setInputType(type);
        edit.setSingleLine();
        edit.setFilters(new InputFilter[]{new InputFilter.LengthFilter(max)});
        edit.setHint(hint);
        edit.setText(value);
        form.addView(edit, Ui.fill());
        return edit;
    }

    private void edit(Item old, String uri) {
        if (old == null && data.items.size() >= ConnectionPresets.MAX) { message("最多保存 24 个预设"); return; }
        Item seed = uri.isEmpty() ? null : new Item("", uri, true);
        LinearLayout form = ui.column();
        form.setPadding(ui.dp(22), ui.dp(12), ui.dp(22), 0);
        EditText name = input(form, "名称（可选）", old == null ? "" : old.name, InputType.TYPE_CLASS_TEXT, 40);
        EditText host = input(form, "IP 地址或域名", seed == null ? "" : seed.host(),
                InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI, 253);
        EditText port = input(form, "端口", seed == null ? "47100" : seed.port(), InputType.TYPE_CLASS_NUMBER, 5);
        form.addView(ui.caption("USB 请填 127.0.0.1，并在电脑运行 nlk usb on。仅使用可信网络。"), ui.top(Ui.fill(), 8));
        ScrollView scroll = new ScrollView(activity);
        scroll.addView(form);
        AlertDialog editor = new AlertDialog.Builder(activity).setTitle(old == null ? "添加预设" : "编辑预设")
                .setView(scroll).setNegativeButton("取消", null).setPositiveButton("完成", null).show();
        editor.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            try {
                String address = ConnectionPresets.endpoint(host.getText().toString(), port.getText().toString());
                Item duplicate = data.find(address);
                if (duplicate != null && duplicate != old) { host.setError("地址和端口重复"); return; }
                Item next = new Item(name.getText().toString(), address, old == null || old.enabled);
                if (old == null) data.items.add(next);
                else {
                    data.items.set(data.items.indexOf(old), next);
                    if (old.uri.equals(data.selection)) data.selection = next.uri;
                }
                editor.dismiss();
                render();
            } catch (IllegalArgumentException e) {
                message(e.getMessage());
            }
        });
    }

    private void save() {
        try {
            data.validate();
            String payload = data.json().toString();
            dialog.getButton(AlertDialog.BUTTON_POSITIVE).setEnabled(false);
            client.call(service -> service.savePresets(payload), result -> {
                if (!dialog.isShowing()) return;
                if (result.optBoolean("ok")) dialog.dismiss();
                else {
                    dialog.getButton(AlertDialog.BUTTON_POSITIVE).setEnabled(true);
                    JSONObject error = result.optJSONObject("error");
                    message(error == null ? "无法保存" : error.optString("message"));
                }
            });
        } catch (JSONException | IllegalArgumentException e) {
            message(e.getMessage());
        }
    }
}
