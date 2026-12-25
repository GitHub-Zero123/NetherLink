#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace apk {
    // Window coordinates are top-left, OpenGL coordinates bottom-left. The
    // launcher can keep its original logical canvas after a surface resize.
    struct Presentation {
        int  width = 1280, height = 720;
        int  canvasWidth = 1280, canvasHeight = 720;
        int  left = 0, bottom = 0, drawWidth = 1280, drawHeight = 720;
        bool scaled() const { return width != canvasWidth || height != canvasHeight; }
        void resize(int w, int h) {
            if (w <= 0 || h <= 0) return;
            width              = w;
            height             = h;
            const double scale = std::min(double(w) / canvasWidth, double(h) / canvasHeight);
            drawWidth          = std::max(1, int(std::round(canvasWidth * scale)));
            drawHeight         = std::max(1, int(std::round(canvasHeight * scale)));
            left               = (width - drawWidth) / 2;
            bottom             = (height - drawHeight) / 2;
        }
        // Do not mistake a sub-viewport, texture, or shadow map for a resize.
        void viewport(int x, int y, int w, int h) {
            if (x || y || !scaled() || w != width || h != height) return;
            canvasWidth  = w;
            canvasHeight = h;
            resize(width, height);
        }
        static int edge(int64_t coord, int size, int canvas, int offset) {
            auto result = offset + std::round(double(coord) * size / canvas);
            return int(std::clamp(result, -16777216.0, 16777216.0));
        }
        int  glX(int64_t x) const { return edge(x, drawWidth, canvasWidth, left); }
        int  glY(int64_t y) const { return edge(y, drawHeight, canvasHeight, bottom); }
        bool pointer(float& x, float& y) const {
            if (!scaled()) return true;
            x = (x - left) * canvasWidth / drawWidth;
            y = (y - (height - bottom - drawHeight)) * canvasHeight / drawHeight;
            return x >= 0 && y >= 0 && x < canvasWidth && y < canvasHeight;
        }
    };
} // namespace apk
