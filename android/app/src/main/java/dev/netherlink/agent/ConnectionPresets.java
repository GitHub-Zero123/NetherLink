package dev.netherlink.agent;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.net.IDN;
import java.net.URI;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.Locale;

/** 只包含地址与显示设置。凭据永远留在服务端，同一台电脑共享一份。 */
public final class ConnectionPresets {
    public static final String AUTO = "auto";
    public static final int MAX = 24;
    public final ArrayList<Item> items = new ArrayList<>();
    public String selection = AUTO;

    public static final class Item {
        public final String name, uri;
        public boolean enabled;

        public Item(String name, String uri, boolean enabled) {
            this.name = name.trim();
            this.uri = uri;
            this.enabled = enabled;
        }

        public String address() { return uri.substring("nl+tcp://".length()); }
        public String host() { return address().substring(0, address().lastIndexOf(':')); }
        public String port() { return address().substring(address().lastIndexOf(':') + 1); }
        public boolean usb() {
            return host().equals("127.0.0.1") || host().equals("localhost") || host().equals("[::1]");
        }
        public String title() { return name.isEmpty() ? (usb() ? "USB 数据线" : host()) : name; }
    }

    public static String endpoint(String input, String portText) {
        String host = input.trim().toLowerCase(Locale.ROOT);
        String port = portText.trim();
        if (!port.matches("[0-9]{1,5}") || Integer.parseInt(port) < 1 || Integer.parseInt(port) > 65535)
            throw new IllegalArgumentException("端口范围为 1–65535");
        if (host.contains(":")) {
            if (!host.startsWith("[")) host = "[" + host + "]";
            if (!host.matches("\\[[0-9a-f:.]+\\]") || URI.create("tcp://" + host).getHost() == null)
                throw new IllegalArgumentException("请输入有效的 IPv6 地址");
        } else {
            try {
                host = IDN.toASCII(host, IDN.USE_STD3_ASCII_RULES).toLowerCase(Locale.ROOT);
            } catch (IllegalArgumentException e) {
                throw new IllegalArgumentException("请输入 IP 或域名，端口请单独填写");
            }
            if (host.isEmpty() || host.length() > 253 || host.equals("."))
                throw new IllegalArgumentException("请输入 IP 或域名");
            if (host.matches("[0-9.]+")) {
                String[] parts = host.split("\\.", -1);
                if (parts.length != 4) throw new IllegalArgumentException("请输入有效的 IPv4 地址");
                for (String part : parts)
                    if (!part.matches("0|[1-9][0-9]{0,2}") || Integer.parseInt(part) > 255)
                        throw new IllegalArgumentException("请输入有效的 IPv4 地址");
            }
        }
        return "nl+tcp://" + host + ":" + Integer.parseInt(port);
    }

    public static ConnectionPresets from(JSONObject data) throws JSONException {
        ConnectionPresets value = new ConnectionPresets();
        value.selection = data.optString("selection", AUTO);
        JSONArray entries = data.optJSONArray("presets");
        if (entries != null) {
            for (int i = 0; i < entries.length(); i++) {
                JSONObject e = entries.getJSONObject(i);
                value.items.add(new Item(e.optString("name"), e.getString("uri"), e.optBoolean("enabled", true)));
            }
        } else {
            for (String uri : data.optString("endpoint").split(",")) {
                if (!uri.isEmpty()) value.items.add(new Item("", uri, true));
            }
            if (value.find(value.selection) == null) value.selection = AUTO;
        }
        return value;
    }

    public Item find(String uri) {
        for (Item item : items) if (item.uri.equals(uri)) return item;
        return null;
    }

    public String targets() {
        ArrayList<String> targets = new ArrayList<>();
        for (Item item : items)
            if (item.enabled && (AUTO.equals(selection) || item.uri.equals(selection))) targets.add(item.uri);
        return String.join(",", targets);
    }

    public void validate() {
        if (items.size() > MAX) throw new IllegalArgumentException("最多保存 24 个预设");
        HashSet<String> seen = new HashSet<>();
        for (Item item : items) {
            if (item.name.length() > 40 || !item.uri.startsWith("nl+tcp://") || item.uri.lastIndexOf(':') < 9
                    || !endpoint(item.host(), item.port()).equals(item.uri))
                throw new IllegalArgumentException("请检查预设名称和地址");
            if (!seen.add(item.uri)) throw new IllegalArgumentException("地址和端口重复");
        }
        if (targets().isEmpty()) throw new IllegalArgumentException("请至少启用并选择一个预设");
    }

    public JSONObject json() throws JSONException {
        JSONArray entries = new JSONArray();
        for (Item item : items) entries.put(new JSONObject().put("name", item.name)
                .put("uri", item.uri).put("enabled", item.enabled));
        return new JSONObject().put("presets", entries).put("selection", selection);
    }
}
