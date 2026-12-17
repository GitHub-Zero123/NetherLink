import dalvik.system.DexClassLoader;

import java.lang.reflect.Method;

/** Run against the packaged scanner dex on Android, not the unshrunk Java classes. */
public final class ScannerDexSmoke {
    // nl::ui::QrCode::encodeText("NLK 测试"), one row per integer, leftmost module in bit 0.
    private static final int[] ROWS = {
            0x1fd57f, 0x105c41, 0x174d5d, 0x17535d, 0x175c5d, 0x104541, 0x1fd57f,
            0xf00, 0x16f3ea, 0xdf4a5, 0x15f97d, 0xb2f2f, 0xc11cf, 0x7e500,
            0x8777f, 0x1a7f41, 0x8d05d, 0x19475d, 0x146e5d, 0x49f41, 0xb847f
    };

    public static void main(String[] args) throws Exception {
        ClassLoader loader = new DexClassLoader(args[0], null, null, ScannerDexSmoke.class.getClassLoader());
        Class<?> type = loader.loadClass("dev.netherlink.scanner.QrDecoder");
        Object decoder = type.getConstructor().newInstance();
        Method argb = type.getMethod("decodeArgb", int[].class, int.class, int.class);
        Method lum = type.getMethod("decodeLuminance", byte[].class, int.class, int.class,
                int.class, int.class, int.class, int.class);
        int edge = (ROWS.length + 8) * 6;
        int stride = edge + 20;
        int[] pixels = new int[edge * edge];
        byte[] camera = new byte[stride * stride];
        if (argb.invoke(decoder, pixels, edge, edge) != null) throw new AssertionError("blank frame");
        for (boolean inverted : new boolean[]{false, true}) {
            for (int i = 0; i < pixels.length; i++) {
                int x = (i % edge) / 6 - 4;
                int y = (i / edge) / 6 - 4;
                boolean dark = x >= 0 && x < ROWS.length && y >= 0 && y < ROWS.length && (ROWS[y] & (1 << x)) != 0;
                pixels[i] = dark != inverted ? 0xff000000 : 0xffffffff;
                camera[(i / edge + 10) * stride + i % edge + 10] = (byte) pixels[i];
            }
            if (!"NLK 测试".equals(argb.invoke(decoder, pixels, edge, edge))
                    || !"NLK 测试".equals(lum.invoke(decoder, camera, stride, stride, 10, 10, edge, edge))) {
                throw new AssertionError("QR decoding failed, inverted=" + inverted);
            }
        }
        System.out.println("Scanner dex OK: normal, inverted, cropped luminance, ARGB and blank");
    }
}
