#pragma once
#include "apk.hpp"
#include "timing.hpp"
#include "presentation.hpp"
#include <memory>
#include <array>

namespace nldyn {
    struct State;
}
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
            bool           capture  = false,
            unsigned       samples  = 0,
            bool           windowed = false,
            int            interval = -1,
            const wchar_t* cache    = nullptr
        );
        // Only use live GP registers and bounded reads of guest buffers in Run().
        // Operations that change guest memory or need FP registers stay on dispatch().
        static constexpr uint32_t streamBase = 512;
        static bool               isStream(string_view name);
        bool                      registerCommand(string_view, const nldyn::State&);
        Addr                      stream(Host&, const string& name, const uint64_t* args);
        enum class Scalar : uint32_t { texture = 256, buffer, parameter, uniform, active, program, enable, disable };
        void                                scalar(Scalar op, const uint64_t* args);
        FrameMeter                          meter;
        bool                                measuring = false;
        std::chrono::steady_clock::duration cpuTime{}, overlapTime{}, joinTime{};
        uint64_t                            pairedRuns{}, workerInsns{}, pairedRelocks{};
        uint64_t                            tripleRuns{}, thirdInsns{};
        bool                                capture;
        std::array<uint64_t, 4>             firstCounters{}, measuredCounters{};
        uint64_t                            firstRuns{}, measuredRuns{}, firstGuestNs{}, measuredGuestNs{};
        unsigned                            warmSwap{}, finishSwap{}, firstDraw{}, measuredDraws{};
        void                                beginHud();
        void                                report() const;
        void                                checkWindow() const;
        Window*                             nativeWindow() const;
        int                                 clientWidth = Presentation::canvasWidth;
        int                                 clientHeight = Presentation::canvasHeight;
        int                                 capturedWidth{}, capturedHeight{};
        ~Graphics();
        unsigned swaps{}, draws{};
        Bytes    rgba;
        Addr     dispatch(Host&, const string& name);
    };
} // namespace apk
