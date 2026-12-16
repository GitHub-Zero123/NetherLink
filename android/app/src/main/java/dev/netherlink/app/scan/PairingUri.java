package dev.netherlink.app.scan;

import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * 配对 URI（design.md §6.2）：netherlink://pair?v=1&pk=<PC 公钥>&ep=nl+tcp://host:port&ot=<一次性令牌>
 * ep 可以出现多次。自己解析查询串：Android 的 Uri.getQueryParameter 会把 '+' 解码成空格，而 nl+tcp:// 里的 '+' 是字面量。
 */
public final class PairingUri {
    public final int version;
    public final String publicKey;
    public final List<String> endpoints;
    public final String token;
    /** 电脑名（经 adb 发来的 USB 配对请求带上，用于确认对话框）；可为 null */
    public final String pcName;

    private PairingUri(int version, String publicKey, List<String> endpoints, String token, String pcName) {
        this.version = version;
        this.publicKey = publicKey;
        this.endpoints = endpoints;
        this.token = token;
        this.pcName = pcName;
    }

    /** 不是 NetherLink 配对 URI 时返回 null。 */
    public static PairingUri parse(String text) {
        if (text == null) {
            return null;
        }
        String trimmed = text.trim();
        String prefix = "netherlink://pair?";
        if (!trimmed.regionMatches(true, 0, prefix, 0, prefix.length())) {
            return null;
        }
        int version = 0;
        String publicKey = null;
        String token = null;
        String pcName = null;
        List<String> endpoints = new ArrayList<>();
        for (String pair : trimmed.substring(prefix.length()).split("&")) {
            int equals = pair.indexOf('=');
            if (equals <= 0) {
                continue;
            }
            String key = pair.substring(0, equals);
            String value = percentDecode(pair.substring(equals + 1));
            switch (key) {
                case "v":
                    try {
                        version = Integer.parseInt(value);
                    } catch (NumberFormatException ignored) {
                        return null;
                    }
                    break;
                case "pk":
                    publicKey = value;
                    break;
                case "ot":
                    token = value;
                    break;
                case "pc":
                    pcName = value;
                    break;
                case "ep":
                    if (value.startsWith("nl tcp://")) {
                        value = "nl+tcp://" + value.substring("nl tcp://".length()); // 被其他工具按表单编码过
                    }
                    endpoints.add(value);
                    break;
                default:
                    break;
            }
        }
        if (version != 1 || endpoints.isEmpty() || token == null || token.isEmpty()) {
            return null;
        }
        return new PairingUri(version, publicKey, endpoints, token, pcName);
    }

    /** 只解码 %XX，不把 '+' 当作空格。 */
    private static String percentDecode(String text) {
        if (text.indexOf('%') < 0) {
            return text;
        }
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        for (int index = 0; index < bytes.length; index++) {
            if (bytes[index] == '%' && index + 2 < bytes.length) {
                int high = Character.digit(bytes[index + 1], 16);
                int low = Character.digit(bytes[index + 2], 16);
                if (high >= 0 && low >= 0) {
                    out.write(high * 16 + low);
                    index += 2;
                    continue;
                }
            }
            out.write(bytes[index]);
        }
        return new String(out.toByteArray(), StandardCharsets.UTF_8);
    }

    /** 本机回环端点：经 adb reverse 转到电脑的 USB 路线。 */
    public static boolean isLoopback(String endpoint) {
        String address = endpoint.replace("nl+tcp://", "");
        return address.startsWith("127.0.0.1:") || address.startsWith("localhost:") || address.startsWith("[::1]:");
    }

    /** 带 USB（回环）端点：经 adb 发来的配对请求。 */
    public boolean viaUsb() {
        for (String endpoint : endpoints) {
            if (isLoopback(endpoint)) {
                return true;
            }
        }
        return false;
    }

    /** 局域网端点（去掉回环端点）。 */
    public List<String> lanEndpoints() {
        List<String> lan = new ArrayList<>();
        for (String endpoint : endpoints) {
            if (!isLoopback(endpoint)) {
                lan.add(endpoint);
            }
        }
        return lan;
    }

    /** 界面上显示的地址，例如 192.168.1.10:47100。 */
    public String displayAddress() {
        return endpoints.get(0).replace("nl+tcp://", "");
    }
}
