package dev.netherlink.scanner;

import com.google.zxing.BarcodeFormat;
import com.google.zxing.BinaryBitmap;
import com.google.zxing.DecodeHintType;
import com.google.zxing.LuminanceSource;
import com.google.zxing.MultiFormatReader;
import com.google.zxing.NotFoundException;
import com.google.zxing.PlanarYUVLuminanceSource;
import com.google.zxing.RGBLuminanceSource;
import com.google.zxing.Result;
import com.google.zxing.common.HybridBinarizer;

import java.util.Collections;
import java.util.EnumMap;
import java.util.Map;

/**
 * 只识别二维码。由主进程经反射调用（独立的类加载器），所以只暴露基础类型的参数与返回值。
 * 非线程安全：每个扫码会话使用一个实例，在同一个分析线程上调用。
 */
public final class QrDecoder {
    private final MultiFormatReader reader = new MultiFormatReader();

    public QrDecoder() {
        Map<DecodeHintType, Object> hints = new EnumMap<>(DecodeHintType.class);
        hints.put(DecodeHintType.POSSIBLE_FORMATS, Collections.singletonList(BarcodeFormat.QR_CODE));
        hints.put(DecodeHintType.CHARACTER_SET, "UTF-8");
        reader.setHints(hints);
    }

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
            Result result = reader.decodeWithState(new BinaryBitmap(new HybridBinarizer(source)));
            return result.getText();
        } catch (NotFoundException e) {
            // 屏幕上的二维码常是深底亮码或亮度不均：再试一次反色
            try {
                Result result = reader.decodeWithState(new BinaryBitmap(new HybridBinarizer(source.invert())));
                return result.getText();
            } catch (NotFoundException ignored) {
                return null;
            }
        } finally {
            reader.reset();
        }
    }
}
