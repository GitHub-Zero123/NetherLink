#include "bridge.hpp"
#include "netherlink/cli/app.hpp"
#include "netherlink/host/control.hpp"
#include "netherlink/host/daemon.hpp"
#include "netherlink/common/file_tree.hpp"
#include <sstream>
#include <objbase.h>
#include <utility>

namespace nl::gui {
    using namespace std::chrono_literals;
    namespace {
        std::optional<std::string> readVariable(std::string_view name) {
            std::wstring key(name.begin(), name.end());
            DWORD        size = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
            if (!size) return {};
            std::wstring value(size, L'\0');
            const auto   written = GetEnvironmentVariableW(key.c_str(), value.data(), size);
            if (!written || written >= size) return {};
            value.resize(written);
            return pathToUtf8(value);
        }
    } // namespace
    std::filesystem::path homeDirectory() { return host::defaultHome(readVariable); }

    Bridge::Bridge(HWND window, const std::filesystem::path& home)
    : window_(window),
      home_(home),
      watch_([this](std::stop_token s) { watch(s); }),
      worker_([this](std::stop_token s) { execute(s); }) {}
    Bridge::~Bridge() {
        watch_.request_stop();
        worker_.request_stop();
        ready_.notify_all();
    }
    bool Bridge::submit(Args args, const std::string& device) {
        if (busy_ || args.empty()) return false;
        std::lock_guard lock(mutex_);
        busy_    = true;
        target_  = device;
        request_ = std::move(args);
        ready_.notify_all();
        return true;
    }
    std::optional<Reply> Bridge::result() {
        std::lock_guard lock(mutex_);
        if (result_) busy_ = false;
        return std::exchange(result_, {});
    }
    std::optional<Json> Bridge::snapshot() {
        std::lock_guard lock(mutex_);
        auto            result = std::exchange(snapshot_, {});
        ready_.notify_all();
        return result;
    }

    void Bridge::execute(std::stop_token stop) {
        const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (!stop.stop_requested()) {
            Args  args;
            Reply r;
            {
                std::unique_lock lock(mutex_);
                if (!ready_.wait(lock, stop, [&] { return !request_.empty(); })) break;
                args     = std::exchange(request_, {});
                r.device = target_;
            }
            r.command = args.front();
            if (!r.device.empty()) args.insert(args.end(), {"--device", r.device});
            args.emplace_back("--json");
            auto begin = std::chrono::steady_clock::now();
            try {
                // In-process argument vector: no shell, command line or script temporary file.
                std::ostringstream out, err;
                r.code    = cli::run(args, out, err, cli::Environment{readVariable, true});
                r.payload = Json::parse(out.str());
                if (r.code == 0 && (r.command == "shot" || r.command == "ui")) {
                    const auto& data = r.payload.at("data");
                    if (r.command == "shot" || data.contains("shot")) {
                        const auto& shot = r.command == "shot" ? data : data.at("shot");
                        r.preview        = decodePreview(pathFromUtf8(shot.value("path", "")));
                    }
                }
            } catch (const std::exception& e) {
                r.code    = 1;
                r.payload = {{"error", {{"message", e.what()}}}};
            }
            r.milliseconds =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            std::lock_guard lock(mutex_);
            result_ = std::move(r);
            PostMessageW(window_, messageData, 0, 0);
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }

    void Bridge::watch(std::stop_token stop) {
        HANDLE changes = FindFirstChangeNotificationW(
            home_.c_str(),
            FALSE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE
        );
        HANDLE quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!quit || changes == INVALID_HANDLE_VALUE) {
            if (quit) CloseHandle(quit);
            if (changes != INVALID_HANDLE_VALUE) FindCloseChangeNotification(changes);
            return;
        }
        {
            std::stop_callback cancel(stop, [quit] { SetEvent(quit); });
            HANDLE             handles[] = {quit, changes};
            std::string        instance;
            std::uint64_t      after   = 0;
            unsigned           retries = 0;
            while (!stop.stop_requested()) {
                try {
                    auto info = host::readDaemonInfo(home_);
                    if (info && info->activity) {
                        if (info->token != instance) {
                            instance = info->token;
                            after    = 0;
                        }
                        auto reply = host::controlCall(
                            info->port,
                            instance,
                            "activity.wait",
                            {{"after", after}},
                            10min + 5s,
                            stop
                        );
                        if (reply.ok) {
                            const auto next = reply.result.at("cursor").get<std::uint64_t>();
                            retries         = 0;
                            if (next != after) {
                                std::unique_lock lock(mutex_);
                                if (!ready_.wait(lock, stop, [&] { return !snapshot_; })) break;
                                snapshot_ = std::move(reply.result);
                                PostMessageW(window_, messageData, 0, 0);
                                after = next;
                            }
                            continue;
                        }
                    }
                } catch (const std::exception&) { /* A replacement daemon.json can be mid-write. */
                }
                if (after) {
                    std::unique_lock lock(mutex_);
                    if (!ready_.wait(lock, stop, [&] { return !snapshot_; })) break;
                    snapshot_ = Json{{"devices", Json::array()}, {"events", Json::array()}};
                    PostMessageW(window_, messageData, 0, 0);
                    after = 0;
                }
                auto wait =
                    WaitForMultipleObjects(2, handles, FALSE, !instance.empty() && retries++ < 3 ? 500 : INFINITE);
                if (wait == WAIT_OBJECT_0 + 1) {
                    if (!FindNextChangeNotification(changes)) break;
                    retries = 0;
                } else if (wait != WAIT_TIMEOUT) break;
            }
        }
        CloseHandle(quit);
        FindCloseChangeNotification(changes);
    }
} // namespace nl::gui
