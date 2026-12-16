package dev.netherlink.game;

import android.app.Activity;
import android.graphics.Bitmap;
import android.os.Handler;
import android.os.HandlerThread;
import android.view.PixelCopy;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * :game 进程里的截图（agent 经 IGameClient.capture 调用，在 binder 线程上阻塞到完成）。
 * 用 PixelCopy 抓游戏画面（不需要录屏授权）：游戏画在窗口里的 SurfaceView 上，优先抓它，没有时抓窗口。
 * 按 scale 缩放后编码为 PNG 或 JPEG，先写临时文件再改名，agent 再经 file.fetch 通道发给 PC。
 */
final class ScreenCapture {
    private static final long TIMEOUT_MS = 5_000;
    private static HandlerThread thread;

    private ScreenCapture() {}

    static String capture(Activity activity, String paramsJson, String path) {
        try {
            JSONObject params = paramsJson == null || paramsJson.isEmpty() ? new JSONObject() : new JSONObject(paramsJson);
            // 输出尺寸：scale（相对裁剪后区域的倍数）与 max_edge（长边上限，只缩不放）二选一；都没有时原尺寸
            double scale = params.optDouble("scale", 0);
            int maxEdge = params.optInt("max_edge", 0);
            if (params.has("scale") && !(scale > 0 && scale <= 1)) {
                return failure("invalid_argument", "scale 必须在 0 到 1 之间");
            }
            if (params.has("max_edge") && maxEdge < 16) {
                return failure("invalid_argument", "max_edge 至少为 16");
            }
            // 区域：[左, 上, 宽, 高]，占整个画面的比例（0–1），与设备分辨率无关
            double[] region = {0, 0, 1, 1};
            if (params.has("region")) {
                org.json.JSONArray values = params.getJSONArray("region");
                if (values.length() != 4) {
                    return failure("invalid_argument", "region 必须是 [左, 上, 宽, 高] 四个比例");
                }
                for (int index = 0; index < 4; index++) {
                    region[index] = values.getDouble(index);
                }
                if (region[0] < 0 || region[1] < 0 || region[2] <= 0 || region[3] <= 0
                        || region[0] + region[2] > 1.0001 || region[1] + region[3] > 1.0001) {
                    return failure("invalid_argument", "region 超出画面：左、上 ≥ 0，宽、高 > 0，且不超过 1");
                }
            }
            boolean jpg = "jpg".equals(params.optString("format"));
            int quality = Math.max(1, Math.min(100, params.optInt("quality", 85)));

            Window window = activity.getWindow();
            View decor = window != null ? window.getDecorView() : null;
            if (decor == null || decor.getWidth() <= 0 || decor.getHeight() <= 0) {
                return failure("game_world_not_ready", "游戏窗口还没有显示");
            }
            // 游戏画面（含引擎自己画的 UI）在窗口下方的 SurfaceView 图层里；PixelCopy 抓窗口只能得到窗口那一层
            // （实测是纯白），所以优先抓 SurfaceView，找不到时才抓窗口
            SurfaceView surface = findSurface(decor);
            Bitmap frame;
            int copied;
            if (surface != null && surface.getWidth() > 0 && surface.getHeight() > 0) {
                frame = Bitmap.createBitmap(surface.getWidth(), surface.getHeight(), Bitmap.Config.ARGB_8888);
                copied = copy(null, surface, frame);
            } else {
                frame = Bitmap.createBitmap(decor.getWidth(), decor.getHeight(), Bitmap.Config.ARGB_8888);
                copied = copy(window, null, frame);
            }
            if (copied != PixelCopy.SUCCESS) {
                frame.recycle();
                return failure("internal_error", "PixelCopy 失败（" + copied + "）");
            }
            // 先在原始分辨率上裁剪（看局部时细节最多），再缩放
            int fullWidth = frame.getWidth();
            int fullHeight = frame.getHeight();
            int left = (int) Math.floor(region[0] * fullWidth);
            int top = (int) Math.floor(region[1] * fullHeight);
            int cropWidth = Math.max(1, Math.min(fullWidth - left, (int) Math.round(region[2] * fullWidth)));
            int cropHeight = Math.max(1, Math.min(fullHeight - top, (int) Math.round(region[3] * fullHeight)));
            Bitmap cropped = frame;
            if (left != 0 || top != 0 || cropWidth != fullWidth || cropHeight != fullHeight) {
                cropped = Bitmap.createBitmap(frame, left, top, cropWidth, cropHeight);
                frame.recycle();
            }
            double factor = 1;
            if (scale > 0) {
                factor = scale;
            } else if (maxEdge > 0) {
                factor = Math.min(1.0, (double) maxEdge / Math.max(cropWidth, cropHeight));
            }
            Bitmap output = cropped;
            if (factor < 1) {
                int width = Math.max(1, (int) Math.round(cropWidth * factor));
                int height = Math.max(1, (int) Math.round(cropHeight * factor));
                output = Bitmap.createScaledBitmap(cropped, width, height, true);
                cropped.recycle();
            }
            File target = new File(path);
            File temp = new File(path + ".tmp");
            try (FileOutputStream out = new FileOutputStream(temp)) {
                if (!output.compress(jpg ? Bitmap.CompressFormat.JPEG : Bitmap.CompressFormat.PNG, jpg ? quality : 100, out)) {
                    return failure("internal_error", "图片编码失败");
                }
            }
            if (!temp.renameTo(target)) {
                return failure("internal_error", "无法写入 " + target);
            }
            JSONObject result = new JSONObject().put("ok", true).put("width", output.getWidth())
                    .put("height", output.getHeight()).put("bytes", target.length())
                    .put("full_width", fullWidth).put("full_height", fullHeight)
                    // 区域对应的原始画面像素矩形：图上 (u, v) 处的点在全屏上是 (x + u * width / 输出宽, y + v * height / 输出高)
                    .put("region_px", new JSONObject().put("x", left).put("y", top).put("width", cropWidth).put("height", cropHeight));
            output.recycle();
            return result.toString();
        } catch (JSONException e) {
            return failure("invalid_argument", "参数不是 JSON 对象");
        } catch (IOException e) {
            return failure("internal_error", "写入截图失败：" + e.getMessage());
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return failure("timeout", "截图被中断");
        } catch (RuntimeException e) {
            return failure("internal_error", String.valueOf(e.getMessage()));
        }
    }

    // 窗口或 SurfaceView 二选一；结果回调在单独的线程上，避免主线程繁忙时互相等待
    private static int copy(Window window, SurfaceView surface, Bitmap frame) throws InterruptedException {
        CountDownLatch done = new CountDownLatch(1);
        int[] result = {PixelCopy.ERROR_TIMEOUT};
        PixelCopy.OnPixelCopyFinishedListener listener = code -> {
            result[0] = code;
            done.countDown();
        };
        if (window != null) {
            PixelCopy.request(window, frame, listener, handler());
        } else {
            PixelCopy.request(surface, frame, listener, handler());
        }
        return done.await(TIMEOUT_MS, TimeUnit.MILLISECONDS) ? result[0] : PixelCopy.ERROR_TIMEOUT;
    }

    private static synchronized Handler handler() {
        if (thread == null) {
            thread = new HandlerThread("nl-capture");
            thread.start();
        }
        return new Handler(thread.getLooper());
    }

    private static SurfaceView findSurface(View view) {
        if (view instanceof SurfaceView) {
            return (SurfaceView) view;
        }
        if (view instanceof ViewGroup) {
            ViewGroup group = (ViewGroup) view;
            for (int index = 0; index < group.getChildCount(); index++) {
                SurfaceView found = findSurface(group.getChildAt(index));
                if (found != null) {
                    return found;
                }
            }
        }
        return null;
    }

    private static String failure(String code, String message) {
        try {
            return new JSONObject().put("ok", false)
                    .put("error", new JSONObject().put("code", code).put("message", message)).toString();
        } catch (JSONException e) {
            return "{\"ok\":false}";
        }
    }
}
