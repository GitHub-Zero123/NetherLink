#include "graphics.hpp"
#include "program_cache.hpp"
#include "runtime.hpp"
#include "window.hpp"
#include <windows.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <mutex>
#include <GLES3/gl3.h>
#include <bit>
#include <format>
#include <iostream>
#include <set>
#include <type_traits>

namespace apk {
    namespace {
        // Sample only at the two benchmark boundaries. Wall time includes
        // preemption and waits; charge CPU time only to the EGL owner.
        struct MainWork {
            uint64_t instructions{}, cycles{}, cpu100ns{};
            static MainWork read(nldyn::Cpu* cpu) {
                MainWork stamp{nl_dyn_lane_ticks(cpu)};
                FILETIME creation{}, exit{}, kernel{}, user{};
                if (GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
                    stamp.cpu100ns = std::bit_cast<uint64_t>(kernel) + std::bit_cast<uint64_t>(user);
                QueryThreadCycleTime(GetCurrentThread(), &stamp.cycles);
                return stamp;
            }
        };

        struct Module {
            HMODULE handle;
            // All callers supply literal export names. Keep pointers local to this DLL lifetime.
            mutable std::unordered_map<const char*, FARPROC> exports;
            Module(const std::filesystem::path& path) {
                handle = LoadLibraryExW(
                    std::filesystem::absolute(path).c_str(),
                    nullptr,
                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
                );
                if (!handle) throw std::runtime_error("cannot load ANGLE DLL");
            }
            ~Module() { FreeLibrary(handle); }
            template <class T>
            T proc(const char* name) const {
                auto& fn = exports[name];
                if (!fn) fn = GetProcAddress(handle, name);
                if (!fn) throw std::runtime_error(string("missing ANGLE symbol ") + name);
                return std::bit_cast<T>(fn);
            }
        };
        std::vector<EGLint> attributes(Host& host, Addr p, int surfaceType = 0) {
            std::map<int, int> values;
            if (p)
                for (int i = 0;; ++i) {
                    if (i == 64) throw std::runtime_error("bad EGL attributes");
                    auto key = host.get<int>(p + i * 8);
                    if (key == EGL_NONE) break;
                    values[key] = host.get<int>(p + i * 8 + 4);
                }
            if (surfaceType) values[EGL_SURFACE_TYPE] = surfaceType;
            std::vector<int> list;
            for (auto& [k, v] : values) {
                list.push_back(k);
                list.push_back(v);
            }
            list.push_back(EGL_NONE);
            return list;
        }
        constexpr unsigned maxBuffer = 64 << 20;
    } // namespace

    struct Graphics::Driver {
        // EGL_ANDROID_blob_cache has no user-data argument. Only one display
        // may own the callback slot. EGL can call it on compiler threads.
        inline static std::mutex    blobMutex;
        inline static ProgramCache* activeCache{};
        ProgramCache                blobs;
        std::filesystem::path       blobFile;
        bool                        registered{};
        static EGLsizeiANDROID getBlob(const void* key, EGLsizeiANDROID k, void* value, EGLsizeiANDROID n) noexcept {
            if (!key || k <= 0 || size_t(k) > ProgramCache::maxKey || n < 0) return 0;
            try {
                std::lock_guard lock(blobMutex);
                if (activeCache)
                    return EGLsizeiANDROID(
                        activeCache->get({static_cast<const char*>(key), size_t(k)}, value, size_t(n))
                    );
            } catch (...) {}
            return 0;
        }
        static void setBlob(const void* key, EGLsizeiANDROID k, const void* value, EGLsizeiANDROID n) noexcept {
            if (!key || !value || k <= 0 || size_t(k) > ProgramCache::maxKey || n <= 0
                || size_t(n) > ProgramCache::maxValue)
                return;
            try {
                std::lock_guard lock(blobMutex);
                if (activeCache)
                    activeCache->put(
                        {static_cast<const char*>(key), size_t(k)},
                        {static_cast<const uint8_t*>(value), size_t(n)}
                    );
            } catch (...) {}
        }
        void registerCache() {
            if (registered || blobFile.empty()) return;
            auto extensions = egl.proc<decltype(&eglQueryString)>("eglQueryString")(display, EGL_EXTENSIONS);
            if (!extensions || (" " + string(extensions) + " ").find(" EGL_ANDROID_blob_cache ") == string::npos)
                return;
            auto install = reinterpret_cast<PFNEGLSETBLOBCACHEFUNCSANDROIDPROC>(
                egl.proc<decltype(&eglGetProcAddress)>("eglGetProcAddress")("eglSetBlobCacheFuncsANDROID")
            );
            if (!install) return;
            blobs.load(blobFile);
            {
                std::lock_guard lock(blobMutex);
                if (activeCache) return;
                activeCache = &blobs;
                registered  = true;
            }
            install(display, setBlob, getBlob);
        }
        Module                        gl, egl;
        std::unique_ptr<Window>       window;
        int                           forcedInterval = -1, requestedInterval = 1;
        FrameMeter::Clock::time_point lastTitle{};
        unsigned                      lastSwap{};
        GameplayMeter                 gameplay;
        FrameMeter::Clock::duration   swapTime{};
        MainWork                      firstWork{}, lastWork{};
        std::map<Addr, void*>         handles{{0, nullptr}};
        EGLDisplay                    display{};
        Symbols                       strings;
        struct ClientArray {
            GLuint buffer;
            Addr   source;
            size_t size;
        };
        std::map<std::pair<GLuint, GLuint>, ClientArray> client;
        std::map<Addr, GLsync>                           syncs;
        std::map<GLuint, std::pair<Addr, size_t>>        readbacks;
        std::set<GLenum>                                 errors;
        // GLES consumes these arrays synchronously. Reuse capacity across the
        // large batches of short-lived uniforms and vertex uploads in menus.
        std::vector<GLint>   ints;
        std::vector<GLfloat> floats;
        Bytes                staging;
        template <class T>
        std::span<T> scratch(size_t count) {
            auto& buf = [&]() -> std::vector<T>& {
                if constexpr (std::is_same_v<T, GLint>) return ints;
                else if constexpr (std::is_same_v<T, GLfloat>) return floats;
                else return staging;
            }();
            if (buf.size() < count) buf.resize(count);
            return {buf.data(), count};
        }
        GLint getInt(GLenum key) const {
            GLint value = 0;
            gl.proc<decltype(&glGetIntegerv)>("glGetIntegerv")(key, &value);
            return value;
        }
        std::span<uint8_t> bytes(Host& h, Addr address, Addr count) {
            if (count > maxBuffer) throw std::runtime_error("GLES transfer limit");
            auto temp = scratch<uint8_t>(count);
            h.read(address, temp.data(), temp.size());
            return temp;
        }
        explicit Driver(const std::filesystem::path& path) : gl(path / "libGLESv2.dll"), egl(path / "libEGL.dll") {}
        ~Driver() {
            if (display) {
                egl.proc<decltype(&eglMakeCurrent)>("eglMakeCurrent")(display, nullptr, nullptr, nullptr);
                egl.proc<decltype(&eglTerminate)>("eglTerminate")(display);
            }
            if (registered) {
                {
                    std::lock_guard lock(blobMutex);
                    activeCache = nullptr;
                }
                const bool saved = blobs.save(blobFile);
                std::cout << "angle_hits=" << blobs.hits << " misses=" << blobs.misses << " writes=" << blobs.writes
                          << " cache_ok=" << saved << std::endl;
            }
        }
    };

    Graphics::Graphics(
        const std::filesystem::path& path,
        bool                         save,
        unsigned                     samples,
        bool                         windowed,
        int                          interval,
        const wchar_t*               cache
    )
    : driver(std::make_unique<Driver>(path)),
      meter(samples),
      capture(save) {
        driver->forcedInterval = interval;
        if (cache) driver->blobFile = std::filesystem::path(cache) / "angle-v1.bin";
        if (windowed) driver->window = std::make_unique<Window>();
    }
    Window* Graphics::nativeWindow() const { return driver->window.get(); }
    void    Graphics::checkWindow() const {
        if (driver->window && driver->window->closed()) throw WindowClosed{};
    }
    void Graphics::beginHud() {
        warmSwap = swaps + 90;
        // A requested screenshot must not charge a synchronous readback to the measured window.
        finishSwap = warmSwap + meter.target() + (capture && meter.target() ? 1 : 0);
    }
    void Graphics::report() const {
        auto summary = meter.summary();
        auto tail    = meter.summary(meter.target() / 2);
        const auto& first = driver->firstWork;
        const auto& last  = driver->lastWork;
        const auto  mainInsns = last.instructions - first.instructions;
        const auto  cyclesPerInsn = first.cycles && last.cycles >= first.cycles && mainInsns
                                      ? double(last.cycles - first.cycles) / mainInsns
                                      : -1.0;
        const auto  mainMs = first.cpu100ns && last.cpu100ns >= first.cpu100ns
                               ? double(last.cpu100ns - first.cpu100ns) / 10000 / meter.target()
                               : -1.0;
        std::cout << std::format(
            "frames={} fps={:.2f} p50_ms={:.2f} p95_ms={:.2f} p99_ms={:.2f} worst_ms={:.2f} draws={} "
            "exits_per_frame={} insns_per_frame={} compiled={} hot_samples={} shared_hits={} jit_ms={:.2f} "
            "pairs_per_frame={:.1f} worker_insns_per_frame={} overlap_ms={:.2f} "
            "triples_per_frame={:.2f} third_insns_per_frame={} swap_ms={:.3f} within_60hz_pct={:.1f} "
            "within_80hz_pct={:.1f} last_half_fps={:.2f} last_half_p95_ms={:.2f} "
            "last_half_80hz_pct={:.1f} guest_ms={:.2f} wall_ms={:.2f} surface={} interval={} "
            "main_insns_per_frame={} main_cpu_ms={:.3f} main_cycles_per_insn={:.3f} join_ms={:.3f} paired_relocks={}\n",
            meter.target(),
            summary.fps,
            summary.p50,
            summary.p95,
            summary.p99,
            summary.worst,
            measuredDraws,
            measuredRuns / meter.target(),
            measuredCounters[0] / meter.target(),
            measuredCounters[1],
            measuredCounters[2],
            measuredCounters[3],
            std::chrono::duration<double, std::milli>(cpuTime).count() / meter.target(),
            double(pairedRuns) / meter.target(),
            workerInsns / meter.target(),
            std::chrono::duration<double, std::milli>(overlapTime).count() / meter.target(),
            double(tripleRuns) / meter.target(),
            thirdInsns / meter.target(),
            std::chrono::duration<double, std::milli>(driver->swapTime).count() / meter.target(),
            summary.onBudgetPercent,
            summary.within80Percent,
            tail.fps,
            tail.p95,
            tail.within80Percent,
            measuredGuestNs / 1e6,
            1000.0 * meter.target() / summary.fps,
            driver->window ? "window" : "pbuffer",
            driver->forcedInterval >= 0 ? driver->forcedInterval : driver->requestedInterval,
            mainInsns / meter.target(),
            mainMs,
            cyclesPerInsn,
            std::chrono::duration<double, std::milli>(joinTime).count() / meter.target(),
            pairedRelocks
        );
    }
    Graphics::~Graphics() = default;

// Only statically typed, allowlisted calls reach the driver. A dlsym result
// is a guest SVC trampoline, not an arbitrary Windows function pointer.
#define GL(fn)  driver->gl.proc<decltype(&fn)>(#fn)
#define EGL(fn) driver->egl.proc<decltype(&fn)>(#fn)
    void Graphics::scalar(Scalar op, const uint64_t* args) {
        auto a = GLuint(args[0]), b = GLuint(args[1]);
        switch (op) {
        case Scalar::texture:
            GL(glBindTexture)(a, b);
            break;
        case Scalar::buffer:
            GL(glBindBuffer)(a, b);
            break;
        case Scalar::parameter:
            GL(glTexParameteri)(a, b, GLint(args[2]));
            break;
        case Scalar::uniform:
            GL(glUniform1i)(GLint(a), GLint(b));
            break;
        case Scalar::active:
            GL(glActiveTexture)(a);
            break;
        case Scalar::program:
            GL(glUseProgram)(a);
            break;
        case Scalar::enable:
            GL(glEnable)(a);
            break;
        case Scalar::disable:
            GL(glDisable)(a);
            break;
        }
    }
    bool Graphics::registerCommand(string_view n, const nldyn::State& s) {
        auto f = [&](int i) { return std::bit_cast<float>(uint32_t(s.v[i][0])); };
        if (n == "glClearColor") GL(glClearColor)(f(0), f(1), f(2), f(3));
        else if (n == "glClearDepthf") GL(glClearDepthf)(f(0));
        else if (n == "glDepthRangef") GL(glDepthRangef)(f(0), f(1));
        else if (n == "glPolygonOffset") GL(glPolygonOffset)(f(0), f(1));
        else if (n == "glBlendColor") GL(glBlendColor)(f(0), f(1), f(2), f(3));
        else if (n == "glLineWidth") GL(glLineWidth)(f(0));
        else if (n == "glBlendFunc") GL(glBlendFunc)(GLuint(s.x[0]), GLuint(s.x[1]));
        else return false;
        return true;
    }
    Addr Graphics::dispatch(Host& h, const string& n) {
        auto& s = h.state();
        auto& x = s.x;
        Addr  a = x[0], b = x[1], c = x[2], d = x[3];
        auto  A = GLuint(a), B = GLuint(b), C = GLuint(c), D = GLuint(d);
        if (registerCommand(n, s)) return 0;
        auto& handles = driver->handles;
        auto  handle  = [&](void* ptr) -> Addr {
            if (!ptr) return 0;
            auto ref     = h.alloc(8);
            handles[ref] = ptr;
            return ref;
        };
        auto str = [&](const void* p) -> Addr {
            if (!p) return 0;
            auto  data = static_cast<const char*>(p);
            auto& id   = driver->strings[data];
            if (!id) id = h.cstring(data);
            return id;
        };

        if (n == "eglGetDisplay") {
            driver->display = EGL(eglGetDisplay)(EGL_DEFAULT_DISPLAY);
            return handle(driver->display);
        }
        if (n == "eglInitialize") {
            int  major = 0, minor = 0;
            auto ok = EGL(eglInitialize)(handles.at(a), &major, &minor);
            if (ok && handles.at(a) == driver->display) driver->registerCache();
            if (b) h.put(b, major);
            if (c) h.put(c, minor);
            return ok;
        }
        if (n == "eglQueryString") return str(EGL(eglQueryString)(handles.at(a), B));
        if (n == "eglChooseConfig") {
            auto      list  = attributes(h, b, driver->window ? EGL_WINDOW_BIT : EGL_PBUFFER_BIT);
            int       count = 0;
            EGLConfig configs[256]{};
            auto      length = c ? std::min(D, 256u) : 0;
            auto      ok     = EGL(eglChooseConfig)(handles.at(a), list.data(), c ? configs : nullptr, length, &count);
            if (ok) {
                h.put(x[4], count);
                if (c)
                    for (int i = 0; i < std::min<int>(count, length); ++i) h.put(c + i * 8, handle(configs[i]));
            }
            return ok;
        }
        if (n == "eglCreateWindowSurface") {
            const int  attrs[] = {EGL_WIDTH, 1280, EGL_HEIGHT, 720, EGL_NONE};
            const auto display = handles.at(a);
            auto surface = driver->window
                             ? EGL(eglCreateWindowSurface)(display, handles.at(b), driver->window->handle(), nullptr)
                             : EGL(eglCreatePbufferSurface)(display, handles.at(b), attrs);
            if (!surface)
                throw std::runtime_error(std::format("EGL surface creation failed: {:#x}", EGL(eglGetError)()));
            EGLint width = 0, height = 0;
            if (!EGL(eglQuerySurface)(display, surface, EGL_WIDTH, &width)
                || !EGL(eglQuerySurface)(display, surface, EGL_HEIGHT, &height) || width <= 0 || height <= 0)
                throw std::runtime_error(std::format("unexpected EGL surface size {}x{}", width, height));
            layout.resize(width, height);
            std::cout << "surface=" << (driver->window ? "window" : "pbuffer") << " size=" << width << "x" << height
                      << std::endl;
            return handle(surface);
        }
        if (n == "eglGetConfigAttrib" || n == "eglQueryContext" || n == "eglQuerySurface") {
            int  value = 0;
            auto call  = n == "eglGetConfigAttrib" ? EGL(eglGetConfigAttrib)
                       : n == "eglQueryContext"    ? EGL(eglQueryContext)
                                                   : EGL(eglQuerySurface);
            auto ok    = call(handles.at(a), handles.at(b), C, &value);
            if (ok) h.put(d, value);
            return ok;
        }
        if (n == "eglCreateContext")
            return handle(EGL(eglCreateContext)(handles.at(a), handles.at(b), handles.at(c), attributes(h, d).data()));
        if (n == "eglMakeCurrent") {
            auto ok = EGL(eglMakeCurrent)(handles.at(a), handles.at(b), handles.at(c), handles.at(d));
            if (ok && b && driver->forcedInterval >= 0 && !EGL(eglSwapInterval)(handles.at(a), driver->forcedInterval))
                throw std::runtime_error("cannot set swap interval");
            return ok;
        }
        if (n == "eglDestroyContext") return EGL(eglDestroyContext)(handles.at(a), handles.at(b));
        if (n == "eglDestroySurface") return EGL(eglDestroySurface)(handles.at(a), handles.at(b));
        if (n == "eglSwapInterval") {
            auto ok =
                EGL(eglSwapInterval)(handles.at(a), driver->forcedInterval >= 0 ? driver->forcedInterval : int(B));
            if (ok) driver->requestedInterval = int(B);
            return ok;
        }
        if (n == "eglReleaseThread") return EGL(eglReleaseThread)();
        if (n == "eglWaitClient") return EGL(eglWaitClient)();
        if (n == "eglGetError") return EGL(eglGetError)();
        if (n == "eglSwapBuffers") {
            for (int i = 0; i < 16; i++) {
                auto err = GL(glGetError)();
                if (!err) break;
                if (err == GL_OUT_OF_MEMORY || i == 15) throw std::runtime_error("guest GL failure");
                driver->errors.insert(err);
            }
            if (layout.left || layout.bottom || layout.drawWidth != layout.width
                || layout.drawHeight != layout.height) {
                // The launcher clears the entire backbuffer before drawing.
                // Clear only the unused strips, preserving all guest GL state.
                GLint      box[4]{};
                GLboolean  mask[4]{};
                const auto draw    = driver->getInt(GL_DRAW_FRAMEBUFFER_BINDING);
                const auto scissor = GL(glIsEnabled)(GL_SCISSOR_TEST);
                GL(glGetIntegerv)(GL_SCISSOR_BOX, box);
                GL(glGetBooleanv)(GL_COLOR_WRITEMASK, mask);
                if (draw) GL(glBindFramebuffer)(GL_DRAW_FRAMEBUFFER, 0);
                GL(glEnable)(GL_SCISSOR_TEST);
                GL(glColorMask)(1, 1, 1, 1);
                auto bar = [&](int x0, int y0, int w, int ht) {
                    if (w <= 0 || ht <= 0) return;
                    constexpr GLfloat black[]{0, 0, 0, 1};
                    GL(glScissor)(x0, y0, w, ht);
                    GL(glClearBufferfv)(GL_COLOR, 0, black);
                };
                int right = layout.left + layout.drawWidth, top = layout.bottom + layout.drawHeight;
                bar(0, 0, layout.left, layout.height);
                bar(right, 0, layout.width - right, layout.height);
                bar(0, 0, layout.width, layout.bottom);
                bar(0, top, layout.width, layout.height - top);
                GL(glScissor)(box[0], box[1], box[2], box[3]);
                GL(glColorMask)(mask[0], mask[1], mask[2], mask[3]);
                if (!scissor) GL(glDisable)(GL_SCISSOR_TEST);
                if (draw) GL(glBindFramebuffer)(GL_DRAW_FRAMEBUFFER, draw);
            }
            if (capture && (!finishSwap || swaps + 1 == finishSwap)) {
                auto buffer     = driver->getInt(GL_PIXEL_PACK_BUFFER_BINDING),
                     readBuffer = driver->getInt(GL_READ_FRAMEBUFFER_BINDING);
                if (buffer) GL(glBindBuffer)(GL_PIXEL_PACK_BUFFER, 0);
                if (readBuffer) GL(glBindFramebuffer)(GL_READ_FRAMEBUFFER, 0);
                if (!EGL(eglQuerySurface)(handles.at(a), handles.at(b), EGL_WIDTH, &capturedWidth)
                    || !EGL(eglQuerySurface)(handles.at(a), handles.at(b), EGL_HEIGHT, &capturedHeight)
                    || capturedWidth <= 0 || capturedHeight <= 0
                    || uint64_t(capturedWidth) * capturedHeight > 64ull << 20)
                    throw std::runtime_error("invalid capture dimensions");
                rgba.resize(size_t(capturedWidth) * capturedHeight * 4);
                GL(glReadPixels)(0, 0, capturedWidth, capturedHeight, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                if (readBuffer) GL(glBindFramebuffer)(GL_READ_FRAMEBUFFER, readBuffer);
                if (buffer) GL(glBindBuffer)(GL_PIXEL_PACK_BUFFER, buffer);
                if (GL(glGetError)()) throw std::runtime_error("host GL readback failed");
            }
            auto before = measuring ? FrameMeter::Clock::now() : FrameMeter::Clock::time_point{};
            auto ok     = EGL(eglSwapBuffers)(handles.at(a), handles.at(b));
            if (measuring) driver->swapTime += FrameMeter::Clock::now() - before;
            if (!ok) throw std::runtime_error(std::format("eglSwapBuffers failed: {:#x}", EGL(eglGetError)()));
            ++swaps;
            if (driver->window) {
                auto now = FrameMeter::Clock::now();
                if (swaps == 1) {
                    driver->lastTitle = now;
                    driver->lastSwap  = swaps;
                }
                double seconds = std::chrono::duration<double>(now - driver->lastTitle).count();
                if (seconds >= 1) {
                    driver->window->update(swaps, unsigned((swaps - driver->lastSwap) * 10 / seconds + 0.5));
                    driver->lastSwap  = swaps;
                    driver->lastTitle = now;
                }
                if (!meter.target() && warmSwap && swaps >= warmSwap) {
                    bool playing = h.controls.inGame && !IsIconic(driver->window->handle());
                    if (auto stats = driver->gameplay.record(now, layout.width, layout.height, playing))
                        std::cout << std::format(
                            "hud_frames=600 size={}x{} fps={:.2f} p95_ms={:.2f} p99_ms={:.2f} worst_ms={:.2f} "
                            "within_60hz_pct={:.1f} within_80hz_pct={:.1f}",
                            layout.width,
                            layout.height,
                            stats->fps,
                            stats->p95,
                            stats->p99,
                            stats->worst,
                            stats->onBudgetPercent,
                            stats->within80Percent
                        ) << std::endl;
                }
                if (measuring && IsIconic(driver->window->handle()))
                    throw std::runtime_error("window minimized during benchmark");
            }
            if (meter.target() && warmSwap && swaps >= warmSwap && swaps <= warmSwap + meter.target()) {
                // Drain the GPU at both boundaries, not on every game frame.
                if (swaps == warmSwap || swaps == warmSwap + meter.target()) GL(glFinish)();
                auto stamp = FrameMeter::Clock::now();
                if (swaps == warmSwap) {
                    driver->firstWork = MainWork::read(h.cpu.get());
                    nl_dyn_counters(h.cpu.get(), firstCounters.data());
                    firstGuestNs = h.gameTime.read();
                    firstRuns    = h.runs;
                    firstDraw    = draws;
                    if (h.hotspots) nl_dyn_count_imports(h.cpu.get(), true);
                    measuring = true;
                    meter.start(stamp);
                } else {
                    meter.sample(stamp);
                    if (swaps == warmSwap + meter.target()) {
                        if (h.hotspots) nl_dyn_count_imports(h.cpu.get(), false);
                        measuring       = false;
                        measuredGuestNs = h.gameTime.read() - firstGuestNs;
                        driver->lastWork = MainWork::read(h.cpu.get());
                        nl_dyn_counters(h.cpu.get(), measuredCounters.data());
                        for (size_t i = 0; i < measuredCounters.size(); ++i) measuredCounters[i] -= firstCounters[i];
                    }
                    measuredRuns  = h.runs - firstRuns;
                    measuredDraws = draws - firstDraw;
                }
            }
            return ok;
        }
        if (n == "eglGetProcAddress" || (n == "dlsym" && !a)) {
            auto symbol = h.text(n == "dlsym" ? b : a);
            return symbol.starts_with("gl") && GetProcAddress(driver->gl.handle, symbol.c_str()) ? h.trap(symbol) : 0;
        }
        if (n == "glGetString") return str(GL(glGetString)(A));
        if (n == "glGetStringi") return str(GL(glGetStringi)(A, B));
        if (n == "glGetError") {
            if (driver->errors.empty()) return GL(glGetError)();
            return driver->errors.extract(driver->errors.begin()).value();
        }
        if (n == "glGetIntegerv" || n == "glGetFloatv") {
            int count = 1;
            switch (A) {
            case GL_MAX_VIEWPORT_DIMS:
            case GL_ALIASED_LINE_WIDTH_RANGE:
            case GL_ALIASED_POINT_SIZE_RANGE:
            case GL_DEPTH_RANGE:
                count = 2;
                break;
            case GL_VIEWPORT:
            case GL_SCISSOR_BOX:
            case GL_COLOR_CLEAR_VALUE:
            case GL_COLOR_WRITEMASK:
            case GL_BLEND_COLOR:
                count = 4;
                break;
            case GL_COMPRESSED_TEXTURE_FORMATS:
                count = driver->getInt(GL_NUM_COMPRESSED_TEXTURE_FORMATS);
                break;
            case GL_SHADER_BINARY_FORMATS:
                count = driver->getInt(GL_NUM_SHADER_BINARY_FORMATS);
                break;
            case GL_PROGRAM_BINARY_FORMATS:
                count = driver->getInt(GL_NUM_PROGRAM_BINARY_FORMATS);
                break;
            }
            if (count < 0 || count > 4096) throw std::runtime_error("invalid GL query length");
            if (n == "glGetIntegerv") {
                GLint buf[4096]{};
                GL(glGetIntegerv)(A, buf);
                h.write(b, buf, count * 4);
            } else {
                GLfloat buf[4096]{};
                GL(glGetFloatv)(A, buf);
                h.write(b, buf, count * 4);
            }
            return 0;
        }
        if (n == "glPixelStorei" && (A == GL_PACK_ROW_LENGTH || A == GL_PACK_SKIP_ROWS || A == GL_PACK_SKIP_PIXELS)
            && B)
            throw std::runtime_error("non-contiguous pixel packing");
#define INVOKE(fn, ...)                                                                                                \
    if (n == #fn) {                                                                                                    \
        GL(fn)(__VA_ARGS__);                                                                                           \
        return 0;                                                                                                      \
    }
        INVOKE(glFlush)
        INVOKE(glFinish)
        INVOKE(glReleaseShaderCompiler)
        INVOKE(glStencilMaskSeparate, A, B)
        INVOKE(glFrontFace, A)
        INVOKE(glGenerateMipmap, A)
        INVOKE(glBindRenderbuffer, A, B)
        INVOKE(glFramebufferRenderbuffer, A, B, C, D)
        INVOKE(glReadBuffer, A)
        INVOKE(glBlendEquationSeparate, A, B)
        INVOKE(glPixelStorei, A, B)
        INVOKE(glCompileShader, A)
        INVOKE(glAttachShader, A, B)
        INVOKE(glDetachShader, A, B)
        INVOKE(glLinkProgram, A)
        INVOKE(glDeleteShader, A)
        INVOKE(glDeleteProgram, A)
        INVOKE(glBindVertexArray, A)
        INVOKE(glEnableVertexAttribArray, A)
        INVOKE(glDisableVertexAttribArray, A)
        INVOKE(glFramebufferTexture2D, A, B, C, D, int(x[4]))
#undef INVOKE
        using Gen = void(GL_APIENTRY*)(GLsizei, GLuint*);
        using Del = void(GL_APIENTRY*)(GLsizei, const GLuint*);
        Gen gen   = n == "glGenTextures"      ? GL(glGenTextures)
                  : n == "glGenBuffers"       ? GL(glGenBuffers)
                  : n == "glGenFramebuffers"  ? GL(glGenFramebuffers)
                  : n == "glGenRenderbuffers" ? GL(glGenRenderbuffers)
                  : n == "glGenVertexArrays"  ? GL(glGenVertexArrays)
                                              : nullptr;
        Del del   = n == "glDeleteTextures"      ? GL(glDeleteTextures)
                  : n == "glDeleteBuffers"       ? GL(glDeleteBuffers)
                  : n == "glDeleteFramebuffers"  ? GL(glDeleteFramebuffers)
                  : n == "glDeleteRenderbuffers" ? GL(glDeleteRenderbuffers)
                  : n == "glDeleteVertexArrays"  ? GL(glDeleteVertexArrays)
                                                 : nullptr;
        if (gen || del) {
            if (a > 4096) throw std::runtime_error("GL object limit");
            std::vector<GLuint> ids(a);
            if (gen) {
                gen(A, ids.data());
                h.write(b, ids.data(), a * 4);
            } else {
                h.read(b, ids.data(), a * 4);
                del(A, ids.data());
            }
            return 0;
        }
        if (n == "glTexStorage2D") {
            auto height = GLuint(x[4]);
            if (D > 8192 || height > 8192 || uint64_t(D) * height > 16 << 20)
                throw std::runtime_error("oversized texture");
            GL(glTexStorage2D)(A, B, C, D, height);
            return 0;
        }
        if (n == "glTexSubImage2D" || n == "glTexImage2D") {
            bool full = n == "glTexImage2D";
            auto w = full ? D : GLuint(x[4]), height = GLuint(x[full ? 4 : 5]);
            auto fmt = GLuint(x[6]), kind = GLuint(x[7]);
            auto ptr = h.get<Addr>(s.sp);
            if (fmt != GL_RGBA || kind != GL_UNSIGNED_BYTE || w > 8192 || height > 8192
                || uint64_t(w) * height > 16 << 20 || driver->getInt(GL_PIXEL_UNPACK_BUFFER_BINDING)
                || driver->getInt(GL_UNPACK_ROW_LENGTH) || driver->getInt(GL_UNPACK_SKIP_ROWS)
                || driver->getInt(GL_UNPACK_SKIP_PIXELS) || driver->getInt(GL_UNPACK_ALIGNMENT) > 4)
                throw std::runtime_error("unsupported texture data layout");
            auto data = full && !ptr ? std::span<uint8_t>{} : driver->bytes(h, ptr, w * height * 4);
            if (full) GL(glTexImage2D)(A, B, C, w, height, int(x[5]), fmt, kind, data.empty() ? nullptr : data.data());
            else GL(glTexSubImage2D)(A, B, C, D, w, height, fmt, kind, data.data());
            return 0;
        }
        if (n == "glCheckFramebufferStatus") return GL(glCheckFramebufferStatus)(A);
        if (n == "glGetTexParameteriv" && B >= GL_TEXTURE_MAG_FILTER && B <= GL_TEXTURE_WRAP_T) {
            GLint value{};
            GL(glGetTexParameteriv)(A, B, &value);
            h.put(c, value);
            return 0;
        }
        if (n == "glDrawBuffers" && a <= 16) {
            GLenum list[16]{};
            h.read(b, list, a * 4);
            GL(glDrawBuffers)(A, list);
            return 0;
        }
        if (n == "glRenderbufferStorage" && c <= 8192 && d <= 8192 && c * d <= 16 << 20) {
            GL(glRenderbufferStorage)(A, B, C, D);
            return 0;
        }
        if (n == "glFenceSync") {
            auto sync = GL(glFenceSync)(A, B);
            if (!sync) return 0;
            auto id = h.alloc(8);
            driver->syncs.emplace(id, sync);
            return id;
        }
        if (n == "glClientWaitSync") return GL(glClientWaitSync)(driver->syncs.at(a), B, std::min<Addr>(c, 100000000));
        if (n == "glIsSync") return driver->syncs.contains(a);
        if (n == "glDeleteSync") {
            if (a) {
                GL(glDeleteSync)(driver->syncs.at(a));
                driver->syncs.erase(a);
            }
            return 0;
        }
        if (n == "glBlitFramebuffer") {
            auto left = GLint(x[4]), bottom = GLint(x[5]), right = GLint(x[6]), top = GLint(x[7]);
            if (layout.scaled() && !driver->getInt(GL_DRAW_FRAMEBUFFER_BINDING)) {
                left   = layout.glX(left);
                right  = layout.glX(right);
                bottom = layout.glY(bottom);
                top    = layout.glY(top);
            }
            GL(glBlitFramebuffer)(A, B, C, D, left, bottom, right, top, h.get<GLuint>(s.sp), h.get<GLuint>(s.sp + 8));
            return 0;
        }
        // Pixel transfers use offsets into a bound PBO. Never pass a guest pointer to the driver.
        if (n == "glReadPixels" && driver->getInt(GL_PIXEL_PACK_BUFFER_BINDING) && x[4] == GL_RGBA
            && x[5] == GL_UNSIGNED_BYTE && !x[6] && c <= 8192 && d <= 8192 && c * d <= 16 << 20) {
            GL(glReadPixels)(A, B, C, D, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            return 0;
        }
        if (n == "glMapBufferRange" && A == GL_PIXEL_PACK_BUFFER && D == GL_MAP_READ_BIT && c && c <= maxBuffer
            && b <= maxBuffer - c) {
            auto buffer = driver->getInt(GL_PIXEL_PACK_BUFFER_BINDING);
            if (!buffer) throw std::runtime_error("no pixel buffer bound");
            auto ptr = GL(glMapBufferRange)(A, b, c, D);
            if (!ptr) return 0;
            auto& [ref, capacity] = driver->readbacks[buffer];
            if (capacity < c) {
                ref      = h.alloc(c);
                capacity = c;
            }
            h.write(ref, ptr, c);
            return ref;
        }
        if (n == "glUnmapBuffer" && A == GL_PIXEL_PACK_BUFFER) return GL(glUnmapBuffer)(A);
        if (n == "glInvalidateFramebuffer" && b <= 32) {
            GLenum list[32]{};
            h.read(c, list, b * 4);
            GL(glInvalidateFramebuffer)(A, B, list);
            return 0;
        }
        if (n == "glGetShaderPrecisionFormat") {
            GLint range[2]{}, p{};
            GL(glGetShaderPrecisionFormat)(A, B, range, &p);
            h.write(c, range, 8);
            h.put(d, p);
            return 0;
        }
        if (n == "glCreateProgram") return GL(glCreateProgram)();
        if (n == "glCreateShader") return GL(glCreateShader)(A);
        if (n == "glShaderSource" && b && b <= 64) {
            std::vector<string>      parts;
            std::vector<GLint>       lengths;
            std::vector<const char*> sources;
            for (unsigned i = 0; i < B; i++) {
                auto addr   = h.get<Addr>(c + i * 8);
                auto length = d ? h.get<int>(d + i * 4) : -1;
                if (length > 1 << 20) throw std::runtime_error("oversized shader");
                if (length < 0) parts.push_back(h.text(addr));
                else {
                    parts.emplace_back(length, 0);
                    h.read(addr, parts.back().data(), length);
                }
            }
            for (auto& part : parts) {
                lengths.push_back(int(part.size()));
                sources.push_back(part.data());
            }
            GL(glShaderSource)(A, B, sources.data(), lengths.data());
            return 0;
        }
        if (n == "glGetShaderiv" || n == "glGetProgramiv") {
            GLint values[3]{};
            auto  query = n == "glGetShaderiv" ? GL(glGetShaderiv) : GL(glGetProgramiv);
            query(A, B, values);
            h.write(c, values, B == 0x8267 ? 12 : 4);
            return 0;
        }
        if (n == "glGetShaderInfoLog" || n == "glGetProgramInfoLog") {
            if (!b || b > 65536) throw std::runtime_error("invalid log size");
            auto    query = n == "glGetShaderInfoLog" ? GL(glGetShaderInfoLog) : GL(glGetProgramInfoLog);
            GLsizei len   = 0;
            string  strbuf(b, 0);
            query(A, B, &len, strbuf.data());
            if (c) h.put(c, len);
            h.write(d, strbuf.c_str(), len + 1);
            return 0;
        }
        if (n == "glGetUniformLocation" || n == "glGetAttribLocation") {
            auto query = n == "glGetUniformLocation" ? GL(glGetUniformLocation) : GL(glGetAttribLocation);
            return query(A, h.text(b).c_str());
        }
        if (n == "glBindAttribLocation") {
            GL(glBindAttribLocation)(A, B, h.text(c).c_str());
            return 0;
        }
        if ((n == "glGetActiveUniform" || n == "glGetActiveAttrib") && c && c <= 65536) {
            auto    query = n == "glGetActiveUniform" ? GL(glGetActiveUniform) : GL(glGetActiveAttrib);
            GLsizei len{};
            GLint   size{};
            GLenum  type{};
            string  label(c, 0);
            query(A, B, C, &len, &size, &type, label.data());
            if (d) h.put(d, len);
            if (x[4]) h.put(x[4], size);
            if (x[5]) h.put(x[5], type);
            h.write(x[6], label.c_str(), len + 1);
            return 0;
        }
        throw std::runtime_error("unsupported graphics import " + n);
    }

    bool Graphics::isStream(string_view name) {
        return name == "glStencilFuncSeparate" || name == "glStencilOpSeparate" || name == "glColorMask"
            || name == "glDepthMask" || name == "glCullFace" || name == "glStencilMask" || name == "glDepthFunc"
            || name == "glClear" || name == "glClearStencil" || name == "glBlendFuncSeparate"
            || name == "glBindFramebuffer" || name == "glViewport" || name == "glScissor" || name == "glDrawElements"
            || name == "glDrawArrays" || name == "glVertexAttribPointer" || name == "glBufferData"
            || name == "glBufferSubData" || name.starts_with("glUniformMatrix")
            || (name.starts_with("glUniform") && (name.ends_with("fv") || name.ends_with("iv")));
    }

    Addr Graphics::stream(Host& h, const string& n, const uint64_t* x) {
        Addr b = x[1], c = x[2], d = x[3];
        auto A = GLuint(x[0]), B = GLuint(b), C = GLuint(c), D = GLuint(d);

        if (n == "glViewport" || n == "glScissor") {
            auto set  = n == "glViewport" ? GL(glViewport) : GL(glScissor);
            int  left = int(A), bottom = int(B), w = int(C), ht = int(D);
            if (layout.scaled() && w >= 0 && ht >= 0 && !driver->getInt(GL_DRAW_FRAMEBUFFER_BINDING)) {
                if (n == "glViewport") layout.viewport(left, bottom, w, ht);
                int right = layout.glX(int64_t(left) + w), top = layout.glY(int64_t(bottom) + ht);
                left   = layout.glX(left);
                bottom = layout.glY(bottom);
                w      = right - left;
                ht     = top - bottom;
            }
            set(left, bottom, w, ht);
            return 0;
        }
        if (n == "glStencilFuncSeparate") {
            GL(glStencilFuncSeparate)(A, B, C, D);
            return 0;
        }
        if (n == "glStencilOpSeparate") {
            GL(glStencilOpSeparate)(A, B, C, D);
            return 0;
        }
        if (n == "glColorMask") {
            GL(glColorMask)(GLboolean(A), GLboolean(B), GLboolean(C), GLboolean(D));
            return 0;
        }
        if (n == "glDepthMask") {
            GL(glDepthMask)(GLboolean(A));
            return 0;
        }
        if (n == "glCullFace") {
            GL(glCullFace)(A);
            return 0;
        }
        if (n == "glStencilMask") {
            GL(glStencilMask)(A);
            return 0;
        }
        if (n == "glDepthFunc") {
            GL(glDepthFunc)(A);
            return 0;
        }
        if (n == "glClear") {
            GL(glClear)(A);
            return 0;
        }
        if (n == "glClearStencil") {
            GL(glClearStencil)(A);
            return 0;
        }
        if (n == "glBlendFuncSeparate") {
            GL(glBlendFuncSeparate)(A, B, C, D);
            return 0;
        }
        if (n == "glBindFramebuffer") {
            GL(glBindFramebuffer)(A, B);
            return 0;
        }
        if (n == "glBufferData" && b <= maxBuffer) {
            GL(glBufferData)(A, b, c ? driver->bytes(h, c, b).data() : nullptr, D);
            return 0;
        }
        if (n == "glBufferSubData" && b <= maxBuffer && c <= maxBuffer) {
            GL(glBufferSubData)(A, b, c, driver->bytes(h, d, c).data());
            return 0;
        }
        if (b <= 4096 && n.starts_with("glUniform")) {
            if (n.starts_with("glUniformMatrix")) {
                auto matrix = [&](unsigned elements, auto set) {
                    auto values = driver->scratch<GLfloat>(b * elements);
                    h.read(d, values.data(), values.size() * sizeof(GLfloat));
                    set(A, B, GLboolean(c), values.data());
                };
                if (n == "glUniformMatrix2fv") matrix(4, GL(glUniformMatrix2fv));
                else if (n == "glUniformMatrix3fv") matrix(9, GL(glUniformMatrix3fv));
                else if (n == "glUniformMatrix4fv") matrix(16, GL(glUniformMatrix4fv));
                else if (n == "glUniformMatrix2x3fv") matrix(6, GL(glUniformMatrix2x3fv));
                else if (n == "glUniformMatrix3x2fv") matrix(6, GL(glUniformMatrix3x2fv));
                else if (n == "glUniformMatrix2x4fv") matrix(8, GL(glUniformMatrix2x4fv));
                else if (n == "glUniformMatrix4x2fv") matrix(8, GL(glUniformMatrix4x2fv));
                else if (n == "glUniformMatrix3x4fv") matrix(12, GL(glUniformMatrix3x4fv));
                else if (n == "glUniformMatrix4x3fv") matrix(12, GL(glUniformMatrix4x3fv));
                else throw std::runtime_error("unsupported matrix uniform " + n);
                return 0;
            }
#define UNIFORM(fn, type, len)                                                                                         \
    if (n == #fn) {                                                                                                    \
        auto values = driver->scratch<type>(b * len);                                                                  \
        h.read(c, values.data(), values.size() * 4);                                                                   \
        GL(fn)(A, B, values.data());                                                                                   \
        return 0;                                                                                                      \
    }
            UNIFORM(glUniform1fv, GLfloat, 1)
            UNIFORM(glUniform2fv, GLfloat, 2)
            UNIFORM(glUniform3fv, GLfloat, 3)
            UNIFORM(glUniform4fv, GLfloat, 4)
            UNIFORM(glUniform1iv, GLint, 1)
            UNIFORM(glUniform2iv, GLint, 2)
            UNIFORM(glUniform3iv, GLint, 3)
            UNIFORM(glUniform4iv, GLint, 4)
#undef UNIFORM
        }
        if (n == "glVertexAttribPointer") {
            auto key     = std::pair(GLuint(driver->getInt(GL_VERTEX_ARRAY_BINDING)), A);
            auto stride  = GLsizei(x[4]);
            auto address = x[5];
            if (driver->getInt(GL_ARRAY_BUFFER_BINDING)) {
                if (address > maxBuffer) throw std::runtime_error("vertex offset out of bounds");
                if (auto old = driver->client.find(key); old != driver->client.end()) {
                    GL(glDeleteBuffers)(1, &old->second.buffer);
                    driver->client.erase(old);
                }
                GL(glVertexAttribPointer)(A, B, C, GLboolean(D), stride, reinterpret_cast<void*>(address));
            } else {
                // The guest can set up an attribute before binding its real vertices.
                // Never pass a guest address as a Windows pointer, even on a null reset.
                if (!EGL(eglGetCurrentContext)()) return 0;
                if (address && address < page && key.first) {
                    driver->errors.insert(GL_INVALID_OPERATION);
                    return 0;
                }
                size_t extent = 0;
                if (address >= heapBase) {
                    auto it = std::upper_bound(h.starts.begin(), h.starts.end(), address);
                    if (it != h.starts.begin()) {
                        auto base  = *--it;
                        auto entry = h.sizes.find(base);
                        if (entry != h.sizes.end() && address - base < entry->second)
                            extent = entry->second - (address - base);
                    }
                } else if (address >= page) {
                    // Transient vertices may live on a guest stack, outside malloc.
                    std::vector<std::array<Addr, 3>> regions(nl_dyn_regions(h.cpu.get(), nullptr, 0));
                    if (!regions.empty()) nl_dyn_regions(h.cpu.get(), regions.front().data(), regions.size());
                    for (auto r : regions)
                        if (r[0] <= address && address <= r[1] && (r[2] & 1)) {
                            extent = r[1] + 1 - address;
                            break;
                        }
                }
                if ((address >= page && !extent) || extent > 16 << 20)
                    throw std::runtime_error(std::format("invalid guest vertex array at {:#x}", address));
                auto& array = driver->client[key];
                if (!array.buffer) GL(glGenBuffers)(1, &array.buffer);
                array.source = address;
                array.size   = extent;
                GL(glBindBuffer)(GL_ARRAY_BUFFER, array.buffer);
                GL(glVertexAttribPointer)(A, B, C, GLboolean(D), stride, nullptr);
                GL(glBindBuffer)(GL_ARRAY_BUFFER, 0);
            }
            return 0;
        }
        if (n == "glDrawElements" || n == "glDrawArrays") {
            if (!driver->client.empty()) {
                auto vao  = GLuint(driver->getInt(GL_VERTEX_ARRAY_BINDING));
                auto prev = driver->getInt(GL_ARRAY_BUFFER_BINDING);
                for (auto& [key, array] : driver->client)
                    if (key.first == vao) {
                        GLint enabled{};
                        GL(glGetVertexAttribiv)(key.second, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
                        if (!enabled) continue;
                        if (!array.size) {
                            GL(glBindBuffer)(GL_ARRAY_BUFFER, prev);
                            driver->errors.insert(GL_INVALID_OPERATION);
                            return 0;
                        }
                        GL(glBindBuffer)(GL_ARRAY_BUFFER, array.buffer);
                        GL(glBufferData)(
                            GL_ARRAY_BUFFER,
                            array.size,
                            driver->bytes(h, array.source, array.size).data(),
                            GL_STREAM_DRAW
                        );
                    }
                GL(glBindBuffer)(GL_ARRAY_BUFFER, prev);
            }
            if (n == "glDrawElements") {
                if (!driver->getInt(GL_ELEMENT_ARRAY_BUFFER_BINDING) || d > maxBuffer)
                    throw std::runtime_error("no element buffer");
                GL(glDrawElements)(A, B, C, reinterpret_cast<void*>(d));
            } else GL(glDrawArrays)(A, B, C);
            ++draws;
            return 0;
        }
        throw std::runtime_error("unsupported graphics import " + n);
    }
} // namespace apk
