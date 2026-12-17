package dev.netherlink.scanner;

import com.google.zxing.BinaryBitmap;
import com.google.zxing.DecodeHintType;
import com.google.zxing.LuminanceSource;
import com.google.zxing.PlanarYUVLuminanceSource;
import com.google.zxing.RGBLuminanceSource;
import com.google.zxing.ReaderException;
import com.google.zxing.common.HybridBinarizer;
import com.google.zxing.qrcode.QRCodeReader;

import java.util.Collections;
import java.util.Map;

/**
 * 只识别二维码。由主进程经反射调用（独立的类加载器），所以只暴露基础类型的参数与返回值。
 * 非线程安全：每个扫码会话使用一个实例，在同一个分析线程上调用。
 */
public final class QrDecoder {
    // 直接引用二维码解码器，R8 才能排除一维码、PDF417、Aztec 等其他格式。
    private final QRCodeReader reader = new QRCodeReader();
    private static final Map<DecodeHintType, String> HINTS =
            Collections.singletonMap(DecodeHintType.CHARACTER_SET, "UTF-8");

    /** 相机帧的亮度平面（连续存放，每行 dataWidth 字节）。识别失败返回 null。 */
    public String decodeLuminance(byte[] luminance, int dataWidth, int dataHeight, int left, int top, int width, int height) {
        return decode(new PlanarYUVLuminanceSource(luminance, dataWidth, dataHeight, left, top, width, height, false));
    }

    /** ARGB 像素（例如从图片解码），识别失败返回 null。 */
    public String decodeArgb(int[] pixels, int width, int height) {
        return decode(new RGBLuminanceSource(width, height, pixels));
    }

    private String decode(LuminanceSource source) {
        try {
            return reader.decode(new BinaryBitmap(new HybridBinarizer(source)), HINTS).getText();
        } catch (ReaderException e) {
            // 屏幕上的二维码常是深底亮码或亮度不均：再试一次反色
            try {
                return reader.decode(new BinaryBitmap(new HybridBinarizer(source.invert())), HINTS).getText();
            } catch (ReaderException ignored) {
                return null;
            }
        } finally {
            reader.reset();
        }
    }
}
