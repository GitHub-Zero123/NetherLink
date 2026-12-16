package dev.netherlink.runtime;

import android.content.ComponentName;
import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.content.pm.SigningInfo;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

/**
 * 定位手机上已安装的 dev 版，并管理"用户确认使用该运行时"的记录。
 * 不缓存绝对路径：dev 版更新后安装路径会变，每次启动都重新解析。
 */
public final class DevRuntime {
    public static final String PACKAGE = "com.netease.mctest";
    public static final String GAME_ACTIVITY = "com.mojang.minecraftpe.MainActivity";

    /**
     * NetherLink 验证过的大版本（版本名的前两段）。同一大版本内的小版本只是补丁修复，视为已验证。
     * 其他大版本不拒绝：引擎接口在版本之间通常不变，但没有验证过，向导里明确告知用户已验证的是哪些版本、
     * 可能存在兼容问题，由用户自己确认是否使用。
     * 实测记录：3.10.100.301421（模拟器）、3.9.100.297020（真机）。
     */
    public static final String[] VERIFIED_SERIES = {
            "3.9",
            "3.10",
    };

    /**
     * 用户确认记录。用文件而不是 SharedPreferences：待命页（主进程）写入、AgentService（:agent 进程）读取，
     * SharedPreferences 在多进程间会缓存旧值。内容："<versionCode>\n<signerSha256>"。
     */
    private static final String CONFIRMATION_FILE = "runtime-confirmation.txt";

    public static final class Info {
        public String packageName;
        public String versionName;
        public long versionCode;
        public String sourceDir;
        public String[] splitSourceDirs;
        public String nativeLibraryDir;
        public String signerSha256;
        /** 在已验证名单里 */
        public boolean verified;
        /** 引擎库存在（arm64 的 libminecraftpe.so），这是能否使用的底线；版本是否验证过由用户确认 */
        public boolean engineLibraryPresent;
        /** dev 版 MainActivity 在其 Manifest 中声明的主题（GameActivity 要求 AppCompat 主题）；0 表示未声明。 */
        public int gameActivityTheme;
    }

    public static final class NotInstalledException extends Exception {
        NotInstalledException(String message) {
            super(message);
        }
    }

    private DevRuntime() {}

    public static Info detect(Context context) throws NotInstalledException {
        PackageManager pm = context.getPackageManager();
        PackageInfo info;
        try {
            info = pm.getPackageInfo(PACKAGE, PackageManager.GET_SIGNING_CERTIFICATES);
        } catch (PackageManager.NameNotFoundException e) {
            throw new NotInstalledException("未检测到 dev 版（" + PACKAGE + "）");
        }
        ApplicationInfo app = info.applicationInfo;
        Info result = new Info();
        result.packageName = info.packageName;
        result.versionName = info.versionName;
        result.versionCode = info.getLongVersionCode();
        result.sourceDir = app.sourceDir;
        result.splitSourceDirs = app.splitSourceDirs == null ? new String[0] : app.splitSourceDirs;
        result.nativeLibraryDir = app.nativeLibraryDir;
        result.signerSha256 = signerDigest(info.signingInfo);
        result.verified = isVerified(result.versionName);
        result.engineLibraryPresent = app.nativeLibraryDir != null
                && new File(app.nativeLibraryDir, "libminecraftpe.so").isFile();
        result.gameActivityTheme = resolveGameActivityTheme(pm, app);
        return result;
    }

    private static int resolveGameActivityTheme(PackageManager pm, ApplicationInfo app) {
        try {
            int theme = pm.getActivityInfo(new ComponentName(PACKAGE, GAME_ACTIVITY), 0).theme;
            return theme != 0 ? theme : app.theme;
        } catch (PackageManager.NameNotFoundException e) {
            return app.theme;
        }
    }

    /** 版本名的大版本（前两段），例如 3.10.100.301421 → 3.10；无法解析时为 null。 */
    public static String seriesOf(String versionName) {
        if (versionName == null) {
            return null;
        }
        String[] parts = versionName.trim().split("\\.");
        if (parts.length < 2 || !parts[0].matches("\\d+") || !parts[1].matches("\\d+")) {
            return null;
        }
        return Integer.parseInt(parts[0]) + "." + Integer.parseInt(parts[1]);
    }

    public static boolean isVerified(String versionName) {
        String series = seriesOf(versionName);
        for (String verified : VERIFIED_SERIES) {
            if (verified.equals(series)) {
                return true;
            }
        }
        return false;
    }

    /** 版本与签名都和上次确认一致才算已确认；任何一项变化都需要用户重新确认。 */
    public static boolean isConfirmed(Context context, Info info) {
        File file = new File(context.getFilesDir(), CONFIRMATION_FILE);
        if (info.signerSha256 == null || !file.isFile()) {
            return false;
        }
        try {
            String[] lines = new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8).split("\n");
            return lines.length >= 2 && lines[0].trim().equals(Long.toString(info.versionCode))
                    && lines[1].trim().equals(info.signerSha256);
        } catch (IOException e) {
            return false;
        }
    }

    public static void confirm(Context context, Info info) {
        File file = new File(context.getFilesDir(), CONFIRMATION_FILE);
        File temporary = new File(file.getPath() + ".tmp");
        try (FileOutputStream out = new FileOutputStream(temporary)) {
            out.write((info.versionCode + "\n" + info.signerSha256 + "\n").getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            throw new IllegalStateException("cannot record runtime confirmation", e);
        }
        if (!temporary.renameTo(file)) {
            throw new IllegalStateException("cannot record runtime confirmation");
        }
    }

    public static void revoke(Context context) {
        //noinspection ResultOfMethodCallIgnored
        new File(context.getFilesDir(), CONFIRMATION_FILE).delete();
    }

    private static String signerDigest(SigningInfo signing) {
        if (signing == null) {
            return null;
        }
        Signature[] signers = signing.hasMultipleSigners()
                ? signing.getApkContentsSigners()
                : signing.getSigningCertificateHistory();
        if (signers == null || signers.length == 0) {
            return null;
        }
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            // 多签名者时按顺序拼接；单签名者取当前证书（历史数组的最后一个）。
            if (signing.hasMultipleSigners()) {
                for (Signature signer : signers) {
                    digest.update(signer.toByteArray());
                }
            } else {
                digest.update(signers[signers.length - 1].toByteArray());
            }
            StringBuilder hex = new StringBuilder();
            for (byte value : digest.digest()) {
                hex.append(String.format("%02x", value));
            }
            return hex.toString();
        } catch (NoSuchAlgorithmException e) {
            return null;
        }
    }
}
