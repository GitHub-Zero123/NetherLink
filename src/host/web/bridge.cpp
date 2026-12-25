// The workbench's bridge in a browser: the page's server runs nlk and streams the daemon's activity.
#include "bridge.hpp"
#include "host.hpp"
#include "netherlink/host/local_machine.hpp"
#include <algorithm>
#include <random>
#include <utility>

namespace nl::host {
    // workspace.cpp names its temporary file with this; the rest of local_machine.cpp is not built here.
    std::string randomHex(const std::size_t count) {
        std::random_device device;
        std::string        text;
        for (std::size_t i = 0; i < 2 * count; ++i) text += "0123456789abcdef"[device() & 15];
        return text;
    }
} // namespace nl::host

namespace nl::gui {
    // An in-memory file system: the page loads the project file from the server before the
    // workbench starts and stores it after every change.
    namespace {
        Bridge* current = nullptr;
    }
    std::filesystem::path homeDirectory() { return "/home/web_user"; }

    Bridge::Bridge(std::function<void()> wake, const std::filesystem::path& home)
    : wake_(std::move(wake)),
      home_(home) {
        current = this;
    }
    Bridge::~Bridge() { current = nullptr; }
    Bridge* Bridge::active() { return current; }

    bool Bridge::submit(Args args, const std::string& device) {
        if (busy_ || args.empty()) return false;
        const auto text = Json(args).dump(-1, ' ', false, Json::error_handler_t::replace);
        busy_           = true;
        web::run(text, device);
        return true;
    }
    std::optional<Reply> Bridge::result() {
        if (result_) busy_ = false;
        return std::exchange(result_, {});
    }
    std::optional<Json> Bridge::snapshot() { return std::exchange(snapshot_, {}); }

    // Delivered from a page task, never from inside submit(), so the workbench can take it at once.
    void Bridge::deliver(Reply reply) {
        result_ = std::move(reply);
        wake_();
    }
    void Bridge::deliver(Json snapshot) {
        snapshot_ = std::move(snapshot);
        wake_();
    }
} // namespace nl::gui
