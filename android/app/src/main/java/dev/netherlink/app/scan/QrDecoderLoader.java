package dev.netherlink.app.scan;

import android.content.Context;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.Method;

import dalvik.system.DexClassLoader;

/**
 * 加载 assets/scanner/classes.dex 中的 dev.netherlink.scanner.QrDecoder（zxing 包装）。
 * 只在主进程使用：zxing 不进入主 APK 的 classes.dex，游戏进程看不到它，不会替换 dev 版自带的 zxing。
 */
public final class QrDecoderLoader {
    private static final String ASSET = "scanner/classes.dex";
    private static final String CLASS = "dev.netherlink.scanner.QrDecoder";

    /** 一个解码器实例：非线程安全，固定在一个分析线程上使用。 */
    public static final class Decoder {
        private final Object instance;
        private final Method luminance;
        private final Method argb;

        Decoder(Object instance, Method luminance, Method argb) {
            this.instance = instance;
            this.luminance = luminance;
            this.argb = argb;
        }

        public String decodeLuminance(byte[] data, int dataWidth, int dataHeight, int left, int top, int width, int height) {
            try {
                return (String) luminance.invoke(instance, data, dataWidth, dataHeight, left, top, width, height);
            } catch (ReflectiveOperationException e) {
                return null;
            }
        }

        public String decodeArgb(int[] pixels, int width, int height) {
            try {
                return (String) argb.invoke(instance, pixels, width, height);
            } catch (ReflectiveOperationException e) {
                return null;
            }
        }
    }

    private static ClassLoader loader;

    private QrDecoderLoader() {}

    public static synchronized Decoder create(Context context) throws IOException, ReflectiveOperationException {
        if (loader == null) {
            File dex = new File(context.getCodeCacheDir(), "scanner.dex");
            if (dex.exists() && !dex.delete()) {
                throw new IOException("cannot replace " + dex);
            }
            try (InputStream in = context.getAssets().open(ASSET); FileOutputStream out = new FileOutputStream(dex)) {
                byte[] buffer = new byte[64 * 1024];
                for (int n; (n = in.read(buffer)) > 0; ) {
                    out.write(buffer, 0, n);
                }
            }
            // Android 14+ 拒绝加载可写的 dex 文件
            if (!dex.setReadOnly()) {
                throw new IOException("cannot make " + dex + " read-only");
            }
            loader = new DexClassLoader(dex.getAbsolutePath(), null, null, context.getClassLoader());
        }
        Class<?> type = loader.loadClass(CLASS);
        Object instance = type.getConstructor().newInstance();
        Method luminance = type.getMethod("decodeLuminance", byte[].class, int.class, int.class, int.class, int.class, int.class, int.class);
        Method argb = type.getMethod("decodeArgb", int[].class, int.class, int.class);
        return new Decoder(instance, luminance, argb);
    }
}
