#pragma once
#include <algorithm>
#include <cmath>

namespace apk {
    // UI-thread only. The child HWND and absolute input share the exact
    // same rounded rectangle, including the odd pixel on asymmetric bars.
    struct Presentation {
        static constexpr int canvasWidth = 1280, canvasHeight = 720;
        int left{}, top{}, drawWidth = canvasWidth, drawHeight = canvasHeight;

        void resize(int w, int h) {
            if (w <= 0 || h <= 0) return;
            const double scale = std::min(double(w) / canvasWidth, double(h) / canvasHeight);
            drawWidth          = std::max(1, int(std::round(canvasWidth * scale)));
            drawHeight         = std::max(1, int(std::round(canvasHeight * scale)));
            left               = (w - drawWidth) / 2;
            top                = (h - drawHeight + 1) / 2;
        }

        bool pointer(float& x, float& y) const {
            x = (x - left) * canvasWidth / drawWidth;
            y = (y - top) * canvasHeight / drawHeight;
            return x >= 0 && y >= 0 && x < canvasWidth && y < canvasHeight;
        }
    };
} // namespace apk
