import dev.netherlink.agent.ConnectionPresets;
import dev.netherlink.agent.ConnectionPresets.Item;
import org.json.JSONObject;
import java.util.Collections;

// 用 Android 的 org.json 和实际设备运行。
public class ConnectionPresetsSmoke {
    static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    static void invalid(Runnable action) {
        try {
            action.run();
            throw new AssertionError("Expected invalid preset");
        } catch (IllegalArgumentException expected) {}
    }

    public static void main(String[] args) throws Exception {
        String usb = "nl+tcp://127.0.0.1:47100";
        String lan = "nl+tcp://192.168.1.42:47100";
        String vpn = "nl+tcp://100.64.0.42:47100";
        // 离线时只改名称、添加停用项，拨号目标不变，保存后仍应完整恢复。
        ConnectionPresets offline = ConnectionPresets.from(new JSONObject().put("endpoint", lan));
        offline.items.set(0, new Item("家里", lan, true));
        offline.items.add(new Item("远程", vpn, false));
        offline.validate();
        check(offline.targets().equals(lan));
        ConnectionPresets restored = ConnectionPresets.from(new JSONObject(offline.json().toString()));
        check(restored.targets().equals(lan));
        check(restored.find(lan).title().equals("家里"));
        check(!restored.find(vpn).enabled);
        String legacy = String.join(",", usb, lan, vpn);
        ConnectionPresets p = ConnectionPresets.from(new JSONObject().put("endpoint", legacy).put("selection", vpn));
        check(p.targets().equals(vpn));
        p.selection = ConnectionPresets.AUTO;
        check(p.targets().equals(legacy));
        Collections.swap(p.items, 0, 2);
        p.find(usb).enabled = false;
        String host = ConnectionPresets.endpoint("Dev.EXAMPLE.org", "49900");
        check(host.equals("nl+tcp://dev.example.org:49900"));
        p.items.add(new Item("工作室", host, true));
        p.validate();
        ConnectionPresets copy = ConnectionPresets.from(new JSONObject(p.json().toString()));
        check(copy.targets().equals(String.join(",", vpn, lan, host)));
        check(copy.find(host).title().equals("工作室"));
        check(!copy.find(usb).enabled);
        copy.selection = host;
        check(copy.targets().equals(host));
        copy.items.add(new Item("重复", host, true));
        invalid(copy::validate);
        copy.items.remove(copy.find(host));
        copy.items.get(copy.items.size() - 1).enabled = false;
        invalid(copy::validate);
        check(ConnectionPresets.endpoint("fd00::12", "47100").equals("nl+tcp://[fd00::12]:47100"));
        for (String bad : new String[]{"", "a,b", "a/b", "1.2.3", "192.168.1.256", "host:123", "user@domain"})
            invalid(() -> ConnectionPresets.endpoint(bad, "47100"));
        for (String bad : new String[]{"", "0", "65536", "-2", "tcp"})
            invalid(() -> ConnectionPresets.endpoint("host", bad));
        System.out.println("ConnectionPresetsSmoke passed");
    }
}
