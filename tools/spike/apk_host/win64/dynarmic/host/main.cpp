#include "runtime.hpp"
#include "silent_packs.hpp"
#include "graphics.hpp"
#include <iostream>
#include <windows.h>

namespace {
    // Only the guest lanes opt in. Leave ANGLE and JIT compilers alone.
    apk::PerformancePool preferPerformanceCores() {
        // Request HighQoS for the latency-sensitive guest thread only; Windows
        // still controls scheduling, turbo limits and system power policy.
        THREAD_POWER_THROTTLING_STATE qos{
            THREAD_POWER_THROTTLING_CURRENT_VERSION,
            THREAD_POWER_THROTTLING_EXECUTION_SPEED,
            0
        };
        if (SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &qos, sizeof(qos)))
            std::cout << "guest_thread=HighQoS" << std::endl;
        ULONG count{};
        if (!GetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0, &count) || count) return {};
        if (!GetProcessDefaultCpuSets(GetCurrentProcess(), nullptr, 0, &count) || count) return {};
        ULONG bytes{};
        GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
        if (!bytes) return {};
        std::vector<BYTE> buffer(bytes);
        if (!GetSystemCpuSetInformation(
                reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()),
                bytes,
                &bytes,
                GetCurrentProcess(),
                0
            ))
            return {};
        unsigned                                   best = 0, lowest = UINT_MAX;
        std::vector<apk::PerformancePool::Logical> cores;
        for (ULONG pos = 0; pos < bytes;) {
            auto info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data() + pos);
            if (!info->Size) return {};
            pos += info->Size;
            if (info->Type != CpuSetInformation) continue;
            auto& spec = info->CpuSet;
            if (spec.Allocated && !spec.AllocatedToTargetProcess) continue;
            auto tier = unsigned(spec.EfficiencyClass);
            lowest    = std::min(lowest, tier);
            if (tier > best) {
                cores.clear();
                best = tier;
            }
            if (tier == best) cores.push_back({spec.Id, spec.Group, spec.CoreIndex});
        }
        if (best <= lowest || cores.empty()) return {};
        auto pool = apk::PerformancePool::from(std::move(cores));
        if (!SetThreadSelectedCpuSets(GetCurrentThread(), pool.ids.data(), ULONG(pool.ids.size()))) return {};
        std::cout << "preferred_cpus=" << pool.ids.size() << std::endl;
        return pool;
    }
    void saveBitmap(const std::filesystem::path& path, apk::Bytes pixels, int w, int h, bool bottomUp) {
        if (pixels.size() != size_t(w) * h * 4) throw std::runtime_error("no frame captured");
        for (size_t i = 0; i < pixels.size(); i += 4) std::swap(pixels[i], pixels[i + 2]);
        BITMAPINFOHEADER info{};
        info.biSize      = sizeof(info);
        info.biWidth     = w;
        info.biHeight    = bottomUp ? h : -h;
        info.biPlanes    = 1;
        info.biBitCount  = 32;
        info.biSizeImage = DWORD(pixels.size());
        BITMAPFILEHEADER header{};
        header.bfType    = 0x4d42;
        header.bfOffBits = sizeof(header) + sizeof(info);
        header.bfSize    = header.bfOffBits + info.biSizeImage;
        auto file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot create new frame file");
        auto emit = [&](const void* bytes, DWORD size) {
            DWORD written = 0;
            return WriteFile(file, bytes, size, &written, nullptr) && written == size;
        };
        bool ok = emit(&header, sizeof(header)) && emit(&info, sizeof(info)) && emit(pixels.data(), info.biSizeImage);
        CloseHandle(file);
        if (!ok) throw std::runtime_error("cannot write frame");
    }
} // namespace
int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::cerr
            << "usage: nl_apk_host engine APK [--activity | --angle DIR [--window] [--dual-jit | --jit-lanes 1..3] "
               "[--pair-relock] [--native-readers] [--native-weak-lock] [--pgo train|warm|use] [--swap-interval 0|1] "
               "[--ticks N | --until-rpc | --until-world "
               "| --until-hud [--bench-frames N [--profile-jit]]]] [--jit-cache DIR] [--jit-workers 1..4] [--frame "
               "FILE.bmp] | smoke "
               "APK [--frame FILE.bmp]\n";
        return 2;
    }
    bool live = false;
    try {
        const std::wstring_view profile  = argv[1];
        bool                    activity = false, hasTicks = false;
        using Mode                = apk::PgoMode;
        Mode                  pgo = Mode::off;
        std::filesystem::path angle, frame;
        bool                  windowed = false, profileJit = false, nativeReaders = false, weakLock = false;
        bool                  pairRelock = false;
        unsigned              lanes      = 0;
        int                   interval   = -1;
        unsigned              ticks = 32, samples = 0, workers = 0;
        std::string           goal;
        const wchar_t*        cache = nullptr;
        for (int i = 3; i < argc; i++) {
            std::wstring_view arg = argv[i];
            if (arg == L"--window") windowed = true;
            else if (arg == L"--pgo") {
                if (++i >= argc || pgo != Mode::off) throw std::runtime_error("expected --pgo train|warm|use once");
                std::wstring_view value = argv[i];
                if (value == L"train") pgo = Mode::train;
                else if (value == L"warm") pgo = Mode::warm;
                else if (value == L"use") pgo = Mode::use;
                else throw std::runtime_error("expected --pgo train|warm|use");
            } else if (arg == L"--profile-jit") profileJit = true;
            else if (arg == L"--native-readers") nativeReaders = true;
            else if (arg == L"--native-weak-lock") weakLock = true;
            else if (arg == L"--pair-relock") pairRelock = true;
            else if (arg == L"--dual-jit" || arg == L"--jit-lanes") {
                if (lanes) throw std::runtime_error("specify the execution lane count only once");
                if (arg == L"--dual-jit") lanes = 2;
                else {
                    if (++i >= argc) throw std::runtime_error("missing --jit-lanes value");
                    std::wstring_view value = argv[i];
                    if (value.size() != 1 || value[0] < L'1' || value[0] > L'0' + nldyn::maxLanes)
                        throw std::runtime_error("expected --jit-lanes 1..3");
                    lanes = unsigned(value[0] - L'0');
                }
            } else if (arg == L"--jit-workers" && i + 1 < argc) {
                std::wstring_view value = argv[++i];
                if (workers || value.size() != 1 || value[0] < L'1' || value[0] > L'4')
                    throw std::runtime_error("expected --jit-workers 1..4 once");
                workers = unsigned(value[0] - L'0');
            } else if (arg == L"--swap-interval" && i + 1 < argc) {
                std::wstring_view value = argv[++i];
                if (interval != -1 || (value != L"0" && value != L"1"))
                    throw std::runtime_error("expected --swap-interval 0 or 1");
                interval = value == L"0" ? 0 : 1;
            } else if (arg == L"--activity") activity = true;
            else if (arg == L"--jit-cache" && i + 1 < argc) cache = argv[++i];
            else if (arg == L"--until-rpc" || arg == L"--until-world" || arg == L"--until-hud") {
                if (!goal.empty()) throw std::runtime_error("specify only one --until option");
                goal = arg == L"--until-rpc" ? "rpc" : arg == L"--until-world" ? "world" : "hud";
            } else if (arg == L"--angle" && i + 1 < argc) angle = argv[++i];
            else if (arg == L"--frame" && i + 1 < argc) frame = argv[++i];
            else if (arg == L"--bench-frames" && i + 1 < argc) {
                std::wstring_view value = argv[++i];
                if (samples || value.empty() || value.find_first_not_of(L"0123456789") != value.npos)
                    throw std::runtime_error("invalid --bench-frames");
                samples = std::stoul(argv[i]);
                if (!samples || samples > 2400) throw std::runtime_error("frame budget must be 1..2400");
            } else if (arg == L"--ticks" && i + 1 < argc) {
                std::wstring_view number = argv[++i];
                if (hasTicks || number.empty() || number.find_first_not_of(L"0123456789") != number.npos)
                    throw std::runtime_error("invalid --ticks");
                ticks    = std::stoul(argv[i]);
                hasTicks = true;
            } else throw std::runtime_error("unexpected option");
        }
        if (profile != L"engine" && profile != L"smoke") throw std::runtime_error("unknown profile");
        if (profile == L"smoke" && (activity || !angle.empty()))
            throw std::runtime_error("smoke uses its own software surface");
        if (angle.empty()
            && (nativeReaders || weakLock || windowed || interval >= 0 || hasTicks || !goal.empty()
                || (profile == L"engine" && !frame.empty())))
            throw std::runtime_error("rendering requires --angle DIR");
        if ((activity && !angle.empty()) || (hasTicks && !goal.empty()))
            throw std::runtime_error("conflicting run targets");
        if (windowed && !hasTicks && goal.empty()) {
            live = !samples;
            goal = live ? "live" : "hud";
        }
        if (pgo != Mode::off && (!cache || angle.empty() || profileJit))
            throw std::runtime_error(
                "--pgo requires --angle and --jit-cache and cannot be combined with --profile-jit"
            );
        if (pgo == Mode::train && !samples) throw std::runtime_error("--pgo train requires --bench-frames");
        if (profileJit && !samples) throw std::runtime_error("--profile-jit requires --bench-frames");
        if (!lanes) lanes = 1;
        if (pairRelock && lanes < 2) throw std::runtime_error("--pair-relock requires at least two JIT lanes");
        if (lanes > 1 && goal != "hud" && !live)
            throw std::runtime_error("parallel execution needs --until-hud or live window");
        if (live && !frame.empty()) throw std::runtime_error("use --until-hud or --ticks N for a window screenshot");
        if (samples && goal != "hud") throw std::runtime_error("--bench-frames requires --until-hud");
        if (!goal.empty()) ticks = 4096;
        if (!ticks || ticks > 4096) throw std::runtime_error("bad tick limit");
        if (windowed) SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        if (cache) std::filesystem::create_directories(cache);
        if (!workers) workers = 1;
        auto                  start = std::chrono::steady_clock::now();
        apk::Archive          archive(argv[2]);
        apk::SilentPacks      silent(archive);
        apk::Source&          source = profile == L"engine" ? static_cast<apk::Source&>(silent) : archive;
        std::filesystem::path codeCache;
        if (pgo == Mode::warm || pgo == Mode::use)
            codeCache = std::filesystem::path(cache) / (pgo == Mode::warm ? L"pgo-warm" : L"pgo-use");
        apk::Host host(source, codeCache.empty() ? cache : codeCache.c_str(), lanes, workers, weakLock);
        if (pgo != Mode::off) host.pgo = std::make_unique<apk::PgoSession>(pgo, cache);
        host.pairRelock = pairRelock;
        host.launchTime = start;
        if (profileJit) host.hotspots = std::make_unique<apk::Hotspots>();
        if (!angle.empty()) std::cout << "jit_workers=" << workers << " jit_lanes=" << lanes << std::endl;
        auto graphics = angle.empty()
                          ? nullptr
                          : std::make_unique<apk::Graphics>(angle, !frame.empty(), samples, windowed, interval, cache);
        if (graphics) host.performancePool = preferPerformanceCores();
        if (profile == L"engine") host.engine(activity, graphics.get(), ticks, goal, nativeReaders);
        else {
            host.render();
            std::cout << "frame=" << apk::smokeWidth << "x" << apk::smokeHeight << " bytes=" << host.frame.size()
                      << "\n";
            if (host.frame[2] != 100 || host.frame.back() != 255 || host.frame[host.frame.size() - 4] != 255)
                throw std::runtime_error("unexpected software frame");
        }
        if (!frame.empty()) {
            if (graphics)
                saveBitmap(frame, std::move(graphics->rgba), graphics->capturedWidth, graphics->capturedHeight, true);
            else saveBitmap(frame, std::move(host.frame), apk::smokeWidth, apk::smokeHeight, false);
        }
        if (samples) graphics->report();
        if (profileJit) host.reportHotspots();
        if (pgo == Mode::train) host.saveTraining();
        auto stats = host.stats();
        std::cout << "compiled=" << stats[0] << " optimized=" << stats[1] << " restored=" << stats[2]
                  << " cache_errors=" << stats[4]
                  << " seconds=" << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()
                  << '\n';
        return 0;
    } catch (const apk::WindowClosed&) {
        std::cout << (live ? "window closed" : "run interrupted by window close") << std::endl;
        return live ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "blocked: " << e.what() << "\n";
        return 1;
    }
}
