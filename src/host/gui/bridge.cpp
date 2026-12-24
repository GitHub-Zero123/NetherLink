#include "bridge.hpp"
#include "watch.hpp"
#include "netherlink/cli/app.hpp"
#include "netherlink/host/control.hpp"
#include "netherlink/host/daemon.hpp"
#include "netherlink/common/file_tree.hpp"
#include <algorithm>
#include <sstream>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#else
#include <cstdlib>
#endif

namespace nl::gui {
    using namespace std::chrono_literals;
    namespace {
        std::optional<std::string> readVariable(std::string_view name) {
#ifdef _WIN32
            std::wstring key(name.begin(), name.end());
            DWORD        size = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
            if (!size) return {};
            std::wstring value(size, L'\0');
            const auto   written = GetEnvironmentVariableW(key.c_str(), value.data(), size);
            if (!written || written >= size) return {};
            value.resize(written);
            return pathToUtf8(value);
#else
            const char* value = std::getenv(std::string(name).c_str());
            if (!value || !*value) return {};
            return std::string(value);
#endif
        }
    } // namespace
    std::filesystem::path homeDirectory() { return host::defaultHome(readVariable); }

    Bridge::Bridge(std::function<void()> wake, const std::filesystem::path& home)
    : wake_(std::move(wake)),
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
#ifdef _WIN32
        const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED); // screenshot decoding
#endif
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
            // Options go before a "--" that protects values read from the phone.
            Args options{"--json"};
            if (!r.device.empty()) options.insert(options.end(), {"--device", r.device});
            args.insert(std::find(args.begin(), args.end(), "--"), options.begin(), options.end());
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
            {
                std::lock_guard lock(mutex_);
                result_ = std::move(r);
            }
            wake_();
        }
#ifdef _WIN32
        if (SUCCEEDED(com)) CoUninitialize();
#endif
    }

    void Bridge::watch(std::stop_token stop) {
        DirectoryWatch changes(home_);
        if (!changes) return;
        std::stop_callback cancel(stop, [&changes] { changes.cancel(); });
        std::string        instance;
        std::uint64_t      after   = 0;
        unsigned           retries = 0;
        auto               deliver = [&](Json data) {
            {
                std::unique_lock lock(mutex_);
                if (!ready_.wait(lock, stop, [&] { return !snapshot_; })) return false;
                snapshot_ = std::move(data);
            }
            wake_();
            return true;
        };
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
                            if (!deliver(std::move(reply.result))) break;
                            after = next;
                        }
                        continue;
                    }
                }
            } catch (const std::exception&) { /* A replacement daemon.json can be mid-write. */
            }
            if (after) {
                if (!deliver(Json{{"devices", Json::array()}, {"events", Json::array()}})) break;
                after = 0;
            }
            std::optional<std::chrono::milliseconds> limit;
            if (!instance.empty() && retries++ < 3) limit = 500ms;
            const auto woke = changes.wait(limit);
            if (woke == DirectoryWatch::Wake::Cancelled) break;
            if (woke == DirectoryWatch::Wake::Changed) retries = 0;
        }
    }
} // namespace nl::gui
