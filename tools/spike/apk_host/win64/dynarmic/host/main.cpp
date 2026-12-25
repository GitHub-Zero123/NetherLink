#include "runtime.hpp"
#include "graphics.hpp"
#include <iostream>
#include <windows.h>

namespace {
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
        std::cerr << "usage: nl_apk_host engine APK [--activity | --angle DIR [--ticks N | --until-rpc | --until-world "
                     "| --until-hud]] [--jit-cache DIR] [--frame FILE.bmp] | smoke APK [--frame FILE.bmp]\n";
        return 2;
    }
    try {
        const std::wstring_view profile  = argv[1];
        bool                    activity = false, hasTicks = false;
        std::filesystem::path   angle, frame;
        unsigned                ticks = 32;
        std::string             goal;
        const wchar_t*          cache = nullptr;
        for (int i = 3; i < argc; i++) {
            std::wstring_view arg = argv[i];
            if (arg == L"--activity") activity = true;
            else if (arg == L"--jit-cache" && i + 1 < argc) cache = argv[++i];
            else if (arg == L"--until-rpc" || arg == L"--until-world" || arg == L"--until-hud") {
                if (!goal.empty()) throw std::runtime_error("specify only one --until option");
                goal = arg == L"--until-rpc" ? "rpc" : arg == L"--until-world" ? "world" : "hud";
            } else if (arg == L"--angle" && i + 1 < argc) angle = argv[++i];
            else if (arg == L"--frame" && i + 1 < argc) frame = argv[++i];
            else if (arg == L"--ticks" && i + 1 < argc) {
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
        if (angle.empty() && (hasTicks || !goal.empty() || (profile == L"engine" && !frame.empty())))
            throw std::runtime_error("rendering requires --angle DIR");
        if ((activity && !angle.empty()) || (hasTicks && !goal.empty()))
            throw std::runtime_error("conflicting run targets");
        if (!goal.empty()) ticks = 4096;
        if (!ticks || ticks > 4096) throw std::runtime_error("bad tick limit");
        if (cache) std::filesystem::create_directories(cache);
        auto         start = std::chrono::steady_clock::now();
        apk::Archive archive(argv[2]);
        apk::Host    host(archive, cache);
        auto         graphics = angle.empty() ? nullptr : std::make_unique<apk::Graphics>(angle);
        if (profile == L"engine") host.engine(activity, graphics.get(), ticks, goal);
        else {
            host.render();
            std::cout << "frame=" << apk::smokeWidth << "x" << apk::smokeHeight << " bytes=" << host.frame.size()
                      << "\n";
            if (host.frame[2] != 100 || host.frame.back() != 255 || host.frame[host.frame.size() - 4] != 255)
                throw std::runtime_error("unexpected software frame");
        }
        if (!frame.empty()) {
            if (graphics) saveBitmap(frame, std::move(graphics->rgba), 1280, 720, true);
            else saveBitmap(frame, std::move(host.frame), apk::smokeWidth, apk::smokeHeight, false);
        }
        auto stats = host.stats();
        std::cout << "compiled=" << stats[0] << " optimized=" << stats[1] << " restored=" << stats[2]
                  << " cache_errors=" << stats[4]
                  << " seconds=" << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()
                  << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "blocked: " << e.what() << "\n";
        return 1;
    }
}
