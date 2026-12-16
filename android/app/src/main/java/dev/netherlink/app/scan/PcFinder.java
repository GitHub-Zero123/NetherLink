package dev.netherlink.app.scan;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;

import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/**
 * 找配对中的电脑（design.md §6.2 数字配对）：并行试连 TCP 端口，只看端口是否开着，不发任何数据。
 * 先试最可能的地址（模拟器的宿主机地址、上次连接的电脑），再扫本机所在的 /24 局域网段。
 * 回调都在主线程。
 */
public final class PcFinder {
    public static final int DEFAULT_PORT = 47100;
    private static final int PRIORITY_TIMEOUT_MS = 800;
    private static final int SCAN_TIMEOUT_MS = 400;
    private static final int THREADS = 48;
    private static final int SILENCE_MS = 300;

    public interface Listener {
        /** 每找到一个开着端口的地址（host:port）调用一次，按发现先后。 */
        void onFound(String address);

        void onFinished(List<String> found);
    }

    private final Context context;
    private final Handler main = new Handler(Looper.getMainLooper());
    private ExecutorService pool;
    /** 每次查找一个取消标志：旧的查找被取消后即使还有线程在跑，也不会再回调。 */
    private AtomicBoolean current = new AtomicBoolean(true);

    public PcFinder(Context context) {
        this.context = context.getApplicationContext();
    }

    /** Android Studio 模拟器：宿主机是 10.0.2.2，10.0.2.0/24 是虚拟网段。 */
    private static boolean isAndroidEmulator() {
        String hardware = Build.HARDWARE == null ? "" : Build.HARDWARE.toLowerCase();
        return hardware.contains("ranchu") || hardware.contains("goldfish");
    }

    /** Genymotion 等 VirtualBox 系模拟器：宿主机是 10.0.3.2。 */
    private static boolean isVirtualBoxEmulator() {
        String hardware = Build.HARDWARE == null ? "" : Build.HARDWARE.toLowerCase();
        return hardware.contains("vbox");
    }

    /** Android 模拟器（ranchu/goldfish）或常见的第三方模拟器。 */
    public static boolean isEmulator() {
        String hardware = Build.HARDWARE == null ? "" : Build.HARDWARE.toLowerCase();
        String fingerprint = Build.FINGERPRINT == null ? "" : Build.FINGERPRINT.toLowerCase();
        String product = Build.PRODUCT == null ? "" : Build.PRODUCT.toLowerCase();
        return hardware.contains("ranchu") || hardware.contains("goldfish") || hardware.contains("vbox")
                || fingerprint.startsWith("generic") || fingerprint.contains("emulator")
                || product.contains("sdk_gphone") || product.contains("emulator") || product.contains("simulator");
    }

    /** 开始查找；lastHost 为上次连接的电脑地址（可为 null）。再次调用会先取消上一次。 */
    public void start(String lastHost, Listener listener) {
        cancel();
        AtomicBoolean cancelled = new AtomicBoolean(false);
        current = cancelled;
        ExecutorService executor = Executors.newFixedThreadPool(THREADS);
        pool = executor;
        Set<String> priority = new LinkedHashSet<>();
        if (isAndroidEmulator()) {
            priority.add("10.0.2.2"); // Android 模拟器里的宿主机
        } else if (isVirtualBoxEmulator()) {
            priority.add("10.0.3.2"); // Genymotion 的宿主机
        } else if (isEmulator()) {
            priority.add("10.0.2.2");
            priority.add("10.0.3.2");
        }
        if (lastHost != null && !lastHost.isEmpty()) {
            priority.add(lastHost);
        }
        executor.execute(() -> {
            List<String> found = new ArrayList<>();
            Set<String> seen = new LinkedHashSet<>(priority);
            probeAll(executor, new ArrayList<>(priority), PRIORITY_TIMEOUT_MS, found, listener, cancelled);
            List<String> subnet = new ArrayList<>();
            // Android 模拟器的 10.0.2.0/24 是虚拟网段，里面只有宿主机（已在上面试过）
            for (String host : isAndroidEmulator() ? new ArrayList<String>() : subnetHosts()) {
                if (seen.add(host)) {
                    subnet.add(host);
                }
            }
            probeAll(executor, subnet, SCAN_TIMEOUT_MS, found, listener, cancelled);
            if (!cancelled.get()) {
                List<String> result = new ArrayList<>(found);
                main.post(() -> {
                    if (!cancelled.get()) {
                        listener.onFinished(result);
                    }
                });
            }
            executor.shutdown();
        });
    }

    public void cancel() {
        current.set(true);
        if (pool != null) {
            pool.shutdownNow();
            pool = null;
        }
    }

    /** 二维码里有多个端点时：并行试连，返回最先连通的一个；都不通时返回第一个。阻塞调用，不要在主线程。 */
    public static String firstReachable(List<String> endpoints) {
        if (endpoints.size() <= 1) {
            return endpoints.isEmpty() ? null : endpoints.get(0);
        }
        AtomicReference<String> winner = new AtomicReference<>();
        CountDownLatch done = new CountDownLatch(1);
        AtomicInteger remaining = new AtomicInteger(endpoints.size());
        ExecutorService executor = Executors.newFixedThreadPool(Math.min(8, endpoints.size()));
        for (String endpoint : endpoints) {
            executor.execute(() -> {
                String address = endpoint.replace("nl+tcp://", "");
                int colon = address.lastIndexOf(':');
                if (colon > 0) {
                    try {
                        int port = Integer.parseInt(address.substring(colon + 1));
                        if (reachable(address.substring(0, colon).replace("[", "").replace("]", ""), port, PRIORITY_TIMEOUT_MS)
                                && winner.compareAndSet(null, endpoint)) {
                            done.countDown();
                        }
                    } catch (NumberFormatException ignored) {
                        // 端点格式不对，当作不可达
                    }
                }
                if (remaining.decrementAndGet() == 0) {
                    done.countDown();
                }
            });
        }
        try {
            done.await(PRIORITY_TIMEOUT_MS * 2L, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        executor.shutdownNow();
        String result = winner.get();
        return result != null ? result : endpoints.get(0);
    }

    private void probeAll(ExecutorService executor, List<String> hosts, int timeoutMs, List<String> found, Listener listener,
                          AtomicBoolean cancelled) {
        if (hosts.isEmpty() || cancelled.get()) {
            return;
        }
        CountDownLatch latch = new CountDownLatch(hosts.size());
        for (String host : hosts) {
            try {
                executor.execute(() -> {
                    try {
                        if (!cancelled.get() && reachable(host, DEFAULT_PORT, timeoutMs)) {
                            String address = host + ":" + DEFAULT_PORT;
                            synchronized (found) {
                                found.add(address);
                            }
                            main.post(() -> {
                                if (!cancelled.get()) {
                                    listener.onFound(address);
                                }
                            });
                        }
                    } finally {
                        latch.countDown();
                    }
                });
            } catch (java.util.concurrent.RejectedExecutionException e) {
                return; // 已取消
            }
        }
        try {
            latch.await();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /**
     * 端口开着、并且连上后对方保持静默：NetherLink 的电脑端等手机先说话，所以会一直等着。
     * 模拟器的虚拟网络、代理之类会先替任意地址接下连接，随后立刻断开，靠这一点把它们排除。
     */
    private static boolean reachable(String host, int port, int timeoutMs) {
        try (Socket socket = new Socket()) {
            socket.connect(new InetSocketAddress(host, port), timeoutMs);
            socket.setSoTimeout(SILENCE_MS);
            try {
                socket.getInputStream().read();
                return false; // 断开或主动发来数据：都不是电脑端
            } catch (java.net.SocketTimeoutException silent) {
                return true;
            }
        } catch (Exception e) {
            return false;
        }
    }

    /** 当前网络上本机 IPv4 所在 /24 段的其他地址；只扫私有地址段，移动网络等不扫。 */
    private List<String> subnetHosts() {
        List<String> hosts = new ArrayList<>();
        ConnectivityManager connectivity = context.getSystemService(ConnectivityManager.class);
        Network network = connectivity != null ? connectivity.getActiveNetwork() : null;
        LinkProperties properties = network != null ? connectivity.getLinkProperties(network) : null;
        if (properties == null) {
            return hosts;
        }
        for (LinkAddress link : properties.getLinkAddresses()) {
            InetAddress address = link.getAddress();
            if (!(address instanceof Inet4Address) || !address.isSiteLocalAddress()) {
                continue;
            }
            byte[] bytes = address.getAddress();
            int self = bytes[3] & 0xFF;
            String prefix = (bytes[0] & 0xFF) + "." + (bytes[1] & 0xFF) + "." + (bytes[2] & 0xFF) + ".";
            for (int host = 1; host < 255; host++) {
                if (host != self) {
                    hosts.add(prefix + host);
                }
            }
            break;
        }
        return hosts;
    }
}
