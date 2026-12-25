#pragma once
#include "apk.hpp"
#include "timing.hpp"
#include "presentation.hpp"
#include <memory>
#include <array>

namespace apk {
    class Host;
    class Window;
    struct WindowClosed {};
    class Graphics {
        struct Driver;
        std::unique_ptr<Driver> driver;

    public:
        explicit Graphics(
            const std::filesystem::path&,
            bool     capture  = false,
            unsigned samples  = 0,
            bool     windowed = false,
            int      interval = -1
        );
        // Only scalar, pointer-free calls are valid while the CPU is still in Run().
        enum class Scalar : uint32_t { texture = 256, buffer, parameter, uniform, active, program, enable, disable };
        void                                scalar(Scalar op, const uint64_t* args);
        FrameMeter                          meter;
        bool                                measuring = false;
        std::chrono::steady_clock::duration cpuTime{};
        bool                                capture;
        std::array<uint64_t, 4>             firstCounters{}, measuredCounters{};
        uint64_t                            firstRuns{}, measuredRuns{};
        unsigned                            warmSwap{}, finishSwap{}, firstDraw{}, measuredDraws{};
        void                                beginHud();
        void                                report() const;
        void                                checkWindow() const;
        Window*                             nativeWindow() const;
        Presentation                        layout;
        int                                 capturedWidth{}, capturedHeight{};
        ~Graphics();
        unsigned swaps{}, draws{};
        Bytes    rgba;
        Addr     dispatch(Host&, const string& name);
    };
} // namespace apk
