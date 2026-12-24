// No DEX, Java source or engine dependencies. This code runs on the guest CPU.
#include <android/native_activity.h>
#include <android/native_window.h>
#include <stdint.h>

static int started;

static void on_start(ANativeActivity* activity) {
    started = 1;
}

static void on_window(ANativeActivity* activity, ANativeWindow* window) {
    ANativeWindow_Buffer frame;
    if (!started || ANativeWindow_lock(window, &frame, NULL) != 0) {
        return;
    }
    if (frame.format == WINDOW_FORMAT_RGBA_8888) {
        for (int y = 0; y < frame.height; ++y) {
            uint32_t* row = (uint32_t*)frame.bits + y * frame.stride;
            for (int x = 0; x < frame.width; ++x) {
                unsigned r = x * 255 / (frame.width - 1);
                unsigned g = y * 255 / (frame.height - 1);
                unsigned b = ((x / 16) ^ (y / 16)) & 1 ? 200 : 100;
                row[x] = 0xff000000u | b << 16 | g << 8 | r;
            }
        }
    }
    ANativeWindow_unlockAndPost(window);
}

void ANativeActivity_onCreate(ANativeActivity* activity, void* saved, size_t size) {
    activity->callbacks->onStart = on_start;
    activity->callbacks->onNativeWindowCreated = on_window;
}
