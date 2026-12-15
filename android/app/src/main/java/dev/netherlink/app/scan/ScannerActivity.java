package dev.netherlink.app.scan;

import android.Manifest;
import android.animation.ValueAnimator;
import android.annotation.SuppressLint;
import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ImageFormat;
import android.graphics.LinearGradient;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.provider.Settings;
import android.util.Size;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.animation.LinearInterpolator;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.nio.ByteBuffer;
import java.util.Arrays;

import dev.netherlink.BuildConfig;
import dev.netherlink.R;
import dev.netherlink.app.ui.Palette;
import dev.netherlink.app.ui.Ui;

/**
 * 扫描 PC 配对窗口中的二维码。返回 RESULT_OK + EXTRA_RESULT（配对 URI）；用户选择手动输入时返回 RESULT_MANUAL。
 * 相机用平台的 Camera2，解码器见 QrDecoderLoader（不引入 AndroidX，不把 zxing 放进主 dex）。
 */
public final class ScannerActivity extends dev.netherlink.app.NlActivity {
    public static final String EXTRA_RESULT = "pairing_uri";
    public static final int RESULT_MANUAL = RESULT_FIRST_USER + 1;
    /** 仅 debug：解码指定图片文件代替相机（模拟器上验证解码与 URI 处理）。 */
    public static final String EXTRA_DEBUG_IMAGE = "debug_image";

    private static final int REQUEST_CAMERA = 1;
    private static final int MAX_PREVIEW_PIXELS = 1920 * 1080;

    private Ui ui;
    private TextureView preview;
    private Viewfinder viewfinder;
    private TextView hint;
    private TextView torchButton;
    private LinearLayout permissionPanel;
    private final Handler main = new Handler(Looper.getMainLooper());

    private HandlerThread cameraThread;
    private Handler cameraHandler;
    private CameraDevice camera;
    private CameraCaptureSession session;
    private CaptureRequest.Builder request;
    private ImageReader reader;
    private Size previewSize;
    private QrDecoderLoader.Decoder decoder;
    private volatile boolean decoding;
    private volatile boolean finished;
    private boolean torch;
    private boolean hasFlash;
    private byte[] luminance;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        ui = new Ui(this, Palette.of(this));
        Window window = getWindow();
        window.setStatusBarColor(Color.BLACK);
        window.setNavigationBarColor(Color.BLACK);
        window.getDecorView().setSystemUiVisibility(0); // 黑底上使用浅色状态栏图标
        setContentView(buildLayout());
        try {
            decoder = QrDecoderLoader.create(this);
        } catch (Exception error) {
            hint.setText("扫码组件加载失败：" + error.getMessage());
            return;
        }
        String debugImage = BuildConfig.DEBUG ? getIntent().getStringExtra(EXTRA_DEBUG_IMAGE) : null;
        if (debugImage != null) {
            decodeDebugImage(debugImage);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        viewfinder.start();
        if (decoder == null || getIntent().hasExtra(EXTRA_DEBUG_IMAGE)) {
            return;
        }
        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
            permissionPanel.setVisibility(View.GONE);
            startCamera();
        } else {
            requestPermissions(new String[]{Manifest.permission.CAMERA}, REQUEST_CAMERA);
        }
    }

    @Override
    protected void onPause() {
        viewfinder.stop();
        stopCamera();
        super.onPause();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        if (requestCode != REQUEST_CAMERA) {
            return;
        }
        if (results.length > 0 && results[0] == PackageManager.PERMISSION_GRANTED) {
            permissionPanel.setVisibility(View.GONE);
            startCamera();
        } else {
            permissionPanel.setVisibility(View.VISIBLE);
        }
    }

    // ---- 布局 ----------------------------------------------------------------

    private View buildLayout() {
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        preview = new TextureView(this);
        root.addView(preview, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        viewfinder = new Viewfinder(this, ui);
        root.addView(viewfinder, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // 顶栏
        LinearLayout bar = ui.row();
        bar.setPadding(ui.dp(4), ui.dp(36), ui.dp(16), 0);
        FrameLayout close = ui.iconButton(R.drawable.ic_close, "关闭", v -> finish());
        ((android.widget.ImageView) close.getChildAt(0)).setImageTintList(android.content.res.ColorStateList.valueOf(Color.WHITE));
        bar.addView(close);
        TextView title = ui.text("扫码连接电脑", 18, Color.WHITE, true);
        bar.addView(title, ui.start(Ui.wrap(), 4));
        root.addView(bar, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP));

        // 底部：提示与操作
        LinearLayout bottom = ui.column();
        bottom.setGravity(Gravity.CENTER_HORIZONTAL);
        bottom.setPadding(ui.dp(24), 0, ui.dp(24), ui.dp(48));
        hint = ui.text("对准电脑上配对窗口里的二维码", 15, 0xE6FFFFFF, false);
        hint.setGravity(Gravity.CENTER);
        bottom.addView(hint, Ui.fill());
        LinearLayout actions = ui.row();
        actions.setGravity(Gravity.CENTER);
        torchButton = chip(R.drawable.ic_flash, "手电筒", v -> toggleTorch());
        actions.addView(torchButton);
        TextView manual = chip(R.drawable.ic_keyboard, "手动输入", v -> {
            setResult(RESULT_MANUAL);
            finish();
        });
        actions.addView(manual, ui.start(Ui.wrap(), 12));
        bottom.addView(actions, ui.top(Ui.wrap(), 24));
        root.addView(bottom, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM));

        // 没有相机权限时的说明
        permissionPanel = ui.column();
        permissionPanel.setGravity(Gravity.CENTER);
        permissionPanel.setPadding(ui.dp(32), 0, ui.dp(32), 0);
        permissionPanel.setBackgroundColor(Color.BLACK);
        TextView needTitle = ui.text("需要相机权限", 20, Color.WHITE, true);
        needTitle.setGravity(Gravity.CENTER);
        permissionPanel.addView(needTitle, Ui.fill());
        TextView needBody = ui.text("扫码只用于读取电脑配对窗口里的二维码，不会拍照或保存图像。", 15, 0xB3FFFFFF, false);
        needBody.setGravity(Gravity.CENTER);
        needBody.setLineSpacing(0, 1.3f);
        permissionPanel.addView(needBody, ui.top(Ui.fill(), 12));
        TextView settings = ui.button("去设置", Ui.ButtonStyle.FILLED, v -> startActivity(
                new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.parse("package:" + getPackageName()))));
        permissionPanel.addView(settings, ui.top(Ui.wrap(), 24));
        permissionPanel.setVisibility(View.GONE);
        root.addView(permissionPanel, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        return root;
    }

    /** 半透明深色胶囊按钮（相机画面之上）。 */
    private TextView chip(int icon, String label, View.OnClickListener onClick) {
        TextView view = ui.text(label, 14, Color.WHITE, true);
        android.graphics.drawable.Drawable drawable = getDrawable(icon);
        if (drawable != null) {
            drawable = drawable.mutate();
            drawable.setTint(Color.WHITE);
            drawable.setBounds(0, 0, ui.dp(18), ui.dp(18));
            view.setCompoundDrawables(drawable, null, null, null);
            view.setCompoundDrawablePadding(ui.dp(8));
        }
        view.setGravity(Gravity.CENTER);
        view.setMinHeight(ui.dp(44));
        view.setPadding(ui.dp(18), 0, ui.dp(20), 0);
        android.graphics.drawable.GradientDrawable background = ui.rounded(0x59000000, 100);
        background.setStroke(ui.dp(1), 0x33FFFFFF);
        view.setBackground(new android.graphics.drawable.RippleDrawable(
                android.content.res.ColorStateList.valueOf(0x33FFFFFF), background, ui.rounded(0xFFFFFFFF, 100)));
        view.setClickable(true);
        view.setOnClickListener(onClick);
        return view;
    }

    // ---- 相机 ----------------------------------------------------------------

    @SuppressLint("MissingPermission")
    private void startCamera() {
        if (camera != null || finished) {
            return;
        }
        if (!preview.isAvailable()) {
            preview.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
                @Override public void onSurfaceTextureAvailable(SurfaceTexture texture, int width, int height) { startCamera(); }
                @Override public void onSurfaceTextureSizeChanged(SurfaceTexture texture, int width, int height) { applyTransform(); }
                @Override public boolean onSurfaceTextureDestroyed(SurfaceTexture texture) { return true; }
                @Override public void onSurfaceTextureUpdated(SurfaceTexture texture) {}
            });
            return;
        }
        CameraManager manager = getSystemService(CameraManager.class);
        try {
            String cameraId = null;
            for (String id : manager.getCameraIdList()) {
                Integer facing = manager.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
                if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) {
                    cameraId = id;
                    break;
                }
            }
            if (cameraId == null && manager.getCameraIdList().length > 0) {
                cameraId = manager.getCameraIdList()[0];
            }
            if (cameraId == null) {
                hint.setText("这部手机没有可用的相机，请使用手动输入");
                return;
            }
            CameraCharacteristics characteristics = manager.getCameraCharacteristics(cameraId);
            Boolean flash = characteristics.get(CameraCharacteristics.FLASH_INFO_AVAILABLE);
            hasFlash = flash != null && flash;
            torchButton.setVisibility(hasFlash ? View.VISIBLE : View.GONE);
            StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            previewSize = chooseSize(map != null ? map.getOutputSizes(ImageFormat.YUV_420_888) : null);
            cameraThread = new HandlerThread("scanner");
            cameraThread.start();
            cameraHandler = new Handler(cameraThread.getLooper());
            reader = ImageReader.newInstance(previewSize.getWidth(), previewSize.getHeight(), ImageFormat.YUV_420_888, 2);
            reader.setOnImageAvailableListener(this::onFrame, cameraHandler);
            applyTransform();
            manager.openCamera(cameraId, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice device) {
                    camera = device;
                    createSession();
                }

                @Override
                public void onDisconnected(CameraDevice device) {
                    device.close();
                    camera = null;
                }

                @Override
                public void onError(CameraDevice device, int error) {
                    device.close();
                    camera = null;
                    main.post(() -> hint.setText("相机被占用或出错，请稍后重试，或使用手动输入"));
                }
            }, cameraHandler);
        } catch (CameraAccessException | SecurityException error) {
            hint.setText("无法打开相机，请使用手动输入");
        }
    }

    private static Size chooseSize(Size[] sizes) {
        if (sizes == null || sizes.length == 0) {
            return new Size(1280, 720);
        }
        Size[] sorted = sizes.clone();
        Arrays.sort(sorted, (a, b) -> Long.compare((long) b.getWidth() * b.getHeight(), (long) a.getWidth() * a.getHeight()));
        for (Size size : sorted) {
            if ((long) size.getWidth() * size.getHeight() <= MAX_PREVIEW_PIXELS && size.getWidth() >= size.getHeight()) {
                return size;
            }
        }
        return sorted[sorted.length - 1];
    }

    private void createSession() {
        try {
            SurfaceTexture texture = preview.getSurfaceTexture();
            texture.setDefaultBufferSize(previewSize.getWidth(), previewSize.getHeight());
            Surface previewSurface = new Surface(texture);
            request = camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            request.addTarget(previewSurface);
            request.addTarget(reader.getSurface());
            request.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
            camera.createCaptureSession(Arrays.asList(previewSurface, reader.getSurface()), new CameraCaptureSession.StateCallback() {
                @Override
                public void onConfigured(CameraCaptureSession configured) {
                    session = configured;
                    repeat();
                }

                @Override
                public void onConfigureFailed(CameraCaptureSession failed) {
                    main.post(() -> hint.setText("相机初始化失败，请使用手动输入"));
                }
            }, cameraHandler);
        } catch (CameraAccessException | IllegalStateException error) {
            main.post(() -> hint.setText("相机初始化失败，请使用手动输入"));
        }
    }

    private void repeat() {
        if (session == null || request == null) {
            return;
        }
        request.set(CaptureRequest.FLASH_MODE, torch ? CaptureRequest.FLASH_MODE_TORCH : CaptureRequest.FLASH_MODE_OFF);
        try {
            session.setRepeatingRequest(request.build(), null, cameraHandler);
        } catch (CameraAccessException | IllegalStateException ignored) {
            // 会话已经关闭
        }
    }

    private void toggleTorch() {
        if (!hasFlash) {
            return;
        }
        torch = !torch;
        torchButton.setText(torch ? "关闭手电筒" : "手电筒");
        if (cameraHandler != null) {
            cameraHandler.post(this::repeat);
        }
    }

    /** 竖屏下传感器画面旋转 90°：按旋转后的宽高居中裁剪铺满预览区域。 */
    private void applyTransform() {
        if (previewSize == null || preview.getWidth() == 0) {
            return;
        }
        float viewWidth = preview.getWidth();
        float viewHeight = preview.getHeight();
        float contentWidth = previewSize.getHeight();
        float contentHeight = previewSize.getWidth();
        float scale = Math.max(viewWidth / contentWidth, viewHeight / contentHeight);
        Matrix matrix = new Matrix();
        matrix.setScale(scale * contentWidth / viewWidth, scale * contentHeight / viewHeight, viewWidth / 2f, viewHeight / 2f);
        preview.setTransform(matrix);
    }

    private void onFrame(ImageReader source) {
        Image image = source.acquireLatestImage();
        if (image == null) {
            return;
        }
        try {
            if (decoding || finished) {
                return;
            }
            decoding = true;
            int width = image.getWidth();
            int height = image.getHeight();
            Image.Plane plane = image.getPlanes()[0];
            ByteBuffer buffer = plane.getBuffer();
            int rowStride = plane.getRowStride();
            if (luminance == null || luminance.length != width * height) {
                luminance = new byte[width * height];
            }
            for (int row = 0; row < height; row++) {
                buffer.position(row * rowStride);
                buffer.get(luminance, row * width, width);
            }
            String text = decoder.decodeLuminance(luminance, width, height, 0, 0, width, height);
            decoding = false;
            if (text != null) {
                main.post(() -> onDecoded(text));
            }
        } catch (RuntimeException error) {
            decoding = false;
        } finally {
            image.close();
        }
    }

    private void stopCamera() {
        if (session != null) {
            session.close();
            session = null;
        }
        if (camera != null) {
            camera.close();
            camera = null;
        }
        if (reader != null) {
            reader.close();
            reader = null;
        }
        if (cameraThread != null) {
            cameraThread.quitSafely();
            cameraThread = null;
            cameraHandler = null;
        }
    }

    // ---- 结果 ----------------------------------------------------------------

    private void onDecoded(String text) {
        if (finished) {
            return;
        }
        PairingUri pairing = PairingUri.parse(text);
        android.util.Log.i("NetherLink", "scan_decoded valid=" + (pairing != null)
                + (pairing != null ? " endpoint=" + pairing.displayAddress() : ""));
        if (pairing == null) {
            hint.setText("这不是 NetherLink 的配对二维码");
            return;
        }
        finished = true;
        viewfinder.performHapticFeedback(HapticFeedbackConstants.CONFIRM);
        viewfinder.success();
        hint.setText("已识别 " + pairing.displayAddress());
        main.postDelayed(() -> {
            setResult(RESULT_OK, new Intent().putExtra(EXTRA_RESULT, text));
            finish();
        }, 350);
    }

    private void decodeDebugImage(String path) {
        Bitmap bitmap = BitmapFactory.decodeFile(path);
        if (bitmap == null) {
            hint.setText("无法读取图片 " + path);
            return;
        }
        int[] pixels = new int[bitmap.getWidth() * bitmap.getHeight()];
        bitmap.getPixels(pixels, 0, bitmap.getWidth(), 0, 0, bitmap.getWidth(), bitmap.getHeight());
        String text = decoder.decodeArgb(pixels, bitmap.getWidth(), bitmap.getHeight());
        if (text == null) {
            hint.setText("图片中没有识别到二维码");
        } else {
            onDecoded(text);
        }
    }

    // ---- 取景框 --------------------------------------------------------------

    /** 取景框：四周压暗，圆角方框四角描边，一条扫描线上下移动；识别成功后描边变为成功色。 */
    private static final class Viewfinder extends View {
        private final Ui ui;
        private final Paint dim = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint corner = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint line = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path mask = new Path();
        private final RectF frame = new RectF();
        private ValueAnimator animator;
        private float progress;
        private boolean succeeded;

        Viewfinder(Context context, Ui ui) {
            super(context);
            this.ui = ui;
            dim.setColor(0x8C000000);
            corner.setStyle(Paint.Style.STROKE);
            corner.setStrokeWidth(ui.dp(4));
            corner.setStrokeCap(Paint.Cap.ROUND);
            corner.setColor(Color.WHITE);
        }

        void start() {
            if (animator != null || succeeded) {
                return;
            }
            animator = ValueAnimator.ofFloat(0f, 1f);
            animator.setDuration(2200);
            animator.setRepeatCount(ValueAnimator.INFINITE);
            animator.setRepeatMode(ValueAnimator.RESTART);
            animator.setInterpolator(new LinearInterpolator());
            animator.addUpdateListener(a -> {
                progress = (float) a.getAnimatedValue();
                invalidate();
            });
            animator.start();
        }

        void stop() {
            if (animator != null) {
                animator.cancel();
                animator = null;
            }
        }

        void success() {
            succeeded = true;
            stop();
            corner.setColor(ui.palette.dark ? 0xFF7DD3A0 : 0xFF34C27A);
            invalidate();
        }

        @Override
        protected void onDraw(Canvas canvas) {
            float size = Math.min(getWidth(), getHeight()) * 0.68f;
            float left = (getWidth() - size) / 2f;
            float top = (getHeight() - size) / 2f - ui.dp(24);
            frame.set(left, top, left + size, top + size);
            float radius = ui.dp(24);

            mask.reset();
            mask.setFillType(Path.FillType.EVEN_ODD);
            mask.addRect(0, 0, getWidth(), getHeight(), Path.Direction.CW);
            mask.addRoundRect(frame, radius, radius, Path.Direction.CW);
            canvas.drawPath(mask, dim);

            // 四角：圆角弧加两条短边
            float length = radius + ui.dp(18);
            float inset = corner.getStrokeWidth() / 2f;
            RectF arc = new RectF();
            float d = radius * 2;
            arc.set(frame.left + inset, frame.top + inset, frame.left + inset + d, frame.top + inset + d);
            drawCorner(canvas, arc, 180, frame.left + inset, frame.top + inset + radius, frame.left + inset, frame.top + inset + radius + length - radius,
                    frame.left + inset + radius, frame.top + inset, frame.left + inset + length, frame.top + inset);
            arc.set(frame.right - inset - d, frame.top + inset, frame.right - inset, frame.top + inset + d);
            drawCorner(canvas, arc, 270, frame.right - inset - radius, frame.top + inset, frame.right - inset - length, frame.top + inset,
                    frame.right - inset, frame.top + inset + radius, frame.right - inset, frame.top + inset + length);
            arc.set(frame.right - inset - d, frame.bottom - inset - d, frame.right - inset, frame.bottom - inset);
            drawCorner(canvas, arc, 0, frame.right - inset, frame.bottom - inset - radius, frame.right - inset, frame.bottom - inset - length,
                    frame.right - inset - radius, frame.bottom - inset, frame.right - inset - length, frame.bottom - inset);
            arc.set(frame.left + inset, frame.bottom - inset - d, frame.left + inset + d, frame.bottom - inset);
            drawCorner(canvas, arc, 90, frame.left + inset + radius, frame.bottom - inset, frame.left + inset + length, frame.bottom - inset,
                    frame.left + inset, frame.bottom - inset - radius, frame.left + inset, frame.bottom - inset - length);

            if (!succeeded) {
                // 扫描线：两端渐隐的亮线
                float y = frame.top + ui.dp(12) + (frame.height() - ui.dp(24)) * progress;
                float alpha = progress < 0.1f ? progress / 0.1f : progress > 0.9f ? (1f - progress) / 0.1f : 1f;
                int color = Color.argb(Math.round(220 * alpha), 255, 255, 255);
                line.setShader(new LinearGradient(frame.left, 0, frame.right, 0,
                        new int[]{0x00FFFFFF, color, 0x00FFFFFF}, null, Shader.TileMode.CLAMP));
                line.setStrokeWidth(ui.dp(2));
                canvas.drawLine(frame.left + ui.dp(16), y, frame.right - ui.dp(16), y, line);
            }
        }

        private void drawCorner(Canvas canvas, RectF arc, float startAngle, float ax, float ay, float bx, float by,
                                float cx, float cy, float dx, float dy) {
            canvas.drawArc(arc, startAngle, 90, false, corner);
            canvas.drawLine(ax, ay, bx, by, corner);
            canvas.drawLine(cx, cy, dx, dy, corner);
        }
    }
}
