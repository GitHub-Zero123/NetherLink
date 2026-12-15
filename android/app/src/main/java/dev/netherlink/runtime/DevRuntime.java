package dev.netherlink.runtime;

import android.content.ComponentName;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.content.pm.SigningInfo;

import java.io.File;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

/**
 * 定位手机上已安装的 dev 版，并管理"用户确认使用该运行时"的记录。
 * 不缓存绝对路径：dev 版更新后安装路径会变，每次启动都重新解析。
 */
public final class DevRuntime {
    public static final String PACKAGE = "com.netease.mctest";
    public static final String GAME_ACTIVITY = "com.mojang.minecraftpe.MainActivity";

    /** 已适配的 versionCode。未知版本明确拒绝，不尝试运行。 */
    private static final long[] SUPPORTED_VERSION_CODES = {
            840301421L, // 3.10.100.301421
    };

    private static final String PREFS = "runtime";
    private static final String KEY_VERSION_CODE = "confirmed_version_code";
    private static final String KEY_SIGNER = "confirmed_signer_sha256";

    public static final class Info {
        public String packageName;
        public String versionName;
        public long versionCode;
        public String sourceDir;
        public String[] splitSourceDirs;
        public String nativeLibraryDir;
        public String signerSha256;
        public boolean supported;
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
        result.supported = isSupported(result.versionCode);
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

    public static boolean isSupported(long versionCode) {
        for (long supported : SUPPORTED_VERSION_CODES) {
            if (supported == versionCode) {
                return true;
            }
        }
        return false;
    }

    /** 版本与签名都和上次确认一致才算已确认；任何一项变化都需要用户重新确认。 */
    public static boolean isConfirmed(Context context, Info info) {
        SharedPreferences prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        return prefs.getLong(KEY_VERSION_CODE, -1) == info.versionCode
                && info.signerSha256 != null
                && info.signerSha256.equals(prefs.getString(KEY_SIGNER, null));
    }

    public static void confirm(Context context, Info info) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .putLong(KEY_VERSION_CODE, info.versionCode)
                .putString(KEY_SIGNER, info.signerSha256)
                .apply();
    }

    public static void revoke(Context context) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().clear().apply();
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
