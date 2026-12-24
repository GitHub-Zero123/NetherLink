#include "daemon_client.hpp"

#include "netherlink/link/endpoint.hpp"

#include <atomic>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#include "netherlink/ui/pairing_window.hpp"

#include <windows.h>
#else
#include "netherlink/host/posix_process.hpp"
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace nl::cli {

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

constexpr auto kProbeTimeout = 2s;
constexpr auto kStartTimeout = 10s;

std::optional<std::string> env(const Context& context, const std::string_view name) {
    return context.environment != nullptr && context.environment->get ? context.environment->get(name) : std::nullopt;
}


// daemon 日志的最后几行，放进"拉起失败"的提示里，省得 agent 自己去翻。
std::string logTail(const std::filesystem::path& home) {
    std::ifstream in(home / "daemon.log", std::ios::binary);
    if (!in) {
        return {};
    }
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        lines.push_back(line);
        if (lines.size() > 3) {
            lines.erase(lines.begin());
        }
    }
    std::string text;
    for (const auto& line : lines) {
        text += (text.empty() ? "" : " | ") + line;
    }
    return text;
}

#ifdef _WIN32
bool processExited(const int pid) {
    if (pid <= 0) {
        return false;
    }
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return GetLastError() == ERROR_INVALID_PARAMETER;
    }
    const bool exited = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return exited;
}
#endif

bool alive(const std::filesystem::path& home, host::DaemonInfo& info) {
    const auto current = host::readDaemonInfo(home);
    if (!current) {
        return false;
    }
#ifdef _WIN32
    // Windows 下连接已退出的本地端口会等约 2 秒 SYN 超时；若进程已知不在了，直接跳过探测。
    if (processExited(current->pid)) {
        return false;
    }
#endif
    const auto response = host::controlCall(current->port, current->token, "daemon.status", json::object(), kProbeTimeout);
    if (!response.ok) {
        return false;
    }
    info = *current;
    return true;
}

// Resolve the real executable, including a symlink on PATH. Never spawn argv[0] via the shell.
std::filesystem::path executablePath() {
#ifdef _WIN32
    std::wstring exe(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        if (length == 0) return {};
        if (length < exe.size()) {
            exe.resize(length);
            return exe;
        }
        exe.resize(exe.size() * 2);
    }
#elif defined(__APPLE__)
    std::uint32_t size = 1024;
    std::string exe(size, '\0');
    if (_NSGetExecutablePath(exe.data(), &size) != 0) {
        exe.resize(size);
        if (_NSGetExecutablePath(exe.data(), &size) != 0) return {};
    }
    std::error_code error;
    return std::filesystem::canonical(exe.c_str(), error);
#else
    std::error_code error;
    return std::filesystem::read_symlink("/proc/self/exe", error);
#endif
}

// 只有 nlk 本身才自动拉起 daemon：拉起方式是"本程序 + daemon run"，换成别的程序（例如链接了 CLI 的测试）
// 会把那个程序再跑一遍。
bool runningAsNlk(const std::filesystem::path& executable) {
#ifdef _WIN32
    return _wcsicmp(executable.stem().c_str(), L"nlk") == 0;
#else
    return executable.filename() == "nlk";
#endif
}

struct SpawnedDaemon {
    int  pid       = 0;
    bool ephemeral = false;
};

#ifdef _WIN32
bool processInAnyJob(const HANDLE process, const bool fallback) {
    BOOL inJob = FALSE;
    if (!IsProcessInJob(process, nullptr, &inJob)) {
        return fallback;
    }
    return inJob != FALSE;
}
#endif

// 在后台拉起 `nlk daemon run`：不继承任何句柄（否则 agent 的 shell 会一直等管道关闭），脱离当前控制台与作业。
// 返回子进程 PID 以及 daemon 是否未能脱离宿主作业链（ephemeral）。
Result<SpawnedDaemon> spawnDaemon(const std::filesystem::path& executable) {
#ifdef _WIN32
    const auto& exe = executable.native();
    std::wstring command = L"\"" + exe + L"\" daemon run";
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    DWORD flags           = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT | CREATE_BREAKAWAY_FROM_JOB;
    BOOL  created         = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &startup, &process);
    bool  breakawayDenied = false;
    if (!created && GetLastError() == ERROR_ACCESS_DENIED) {
        // 所在作业不允许脱离：留在作业里（命令退出时可能随作业一起结束，下次调用再拉起）
        breakawayDenied = true;
        flags &= ~static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB);
        created = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &startup, &process);
    }
    if (!created) {
        return makeError(ErrorCode::daemon_unavailable, "Cannot start the nlk daemon (error " + std::to_string(GetLastError()) + ")");
    }
    // 检查子进程是否真正脱离了整个作业链（包含嵌套作业）：只要仍受控于禁止脱离的作业，就不能保证命令退出后存活。
    const bool ephemeral = processInAnyJob(process.hProcess, breakawayDenied);
    const int  pid       = static_cast<int>(process.dwProcessId);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return SpawnedDaemon{pid, ephemeral};
#else
    if (auto spawned = host::spawnDaemonProcess(executable); !spawned) {
        return std::move(spawned).error();
    }
    return SpawnedDaemon{0, false};
#endif
}

} // namespace

std::filesystem::path homeFor(const Context& context) {
    return host::defaultHome([&context](std::string_view name) { return env(context, name); });
}

static Result<DaemonConnection> connectDaemon(const Context& context, const bool autostart) {
    DaemonConnection connection;
    connection.home = homeFor(context);
    if (alive(connection.home, connection.info)) {
        if (connection.info.version == NETHERLINK_VERSION || !autostart) {
            return connection;
        }
        if (context.environment && context.environment->desktop)
            return makeError(
                ErrorCode::daemon_unavailable,
                "The running daemon has a different version; restart it manually."
            );
        // 版本不一致：让旧 daemon 退出，由本版本重新拉起
        (void)host::controlCall(connection.info.port, connection.info.token, "daemon.stop", json::object(), kProbeTimeout);
        for (int attempt = 0; attempt < 50 && host::readDaemonInfo(connection.home); ++attempt) {
            std::this_thread::sleep_for(100ms);
        }
    }
    auto exe = executablePath();
    if (context.environment && context.environment->desktop && !exe.empty()) {
#ifdef _WIN32
        exe = exe.parent_path() / L"nlk.exe";
#else
        exe = exe.parent_path() / "nlk"; // NetherLink.app/Contents/MacOS/nlk
#endif
    }
    if (!autostart || !runningAsNlk(exe)) {
        return makeError(ErrorCode::daemon_unavailable, "The nlk daemon is not running", "Run `nlk daemon start`");
    }
    auto spawned = spawnDaemon(exe);
    if (!spawned) {
        return std::move(spawned).error();
    }
    const auto deadline = std::chrono::steady_clock::now() + kStartTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(100ms);
        if (alive(connection.home, connection.info)) {
            connection.ephemeral = spawned.value().ephemeral
                                && (spawned.value().pid <= 0 || connection.info.pid == spawned.value().pid);
            return connection;
        }
#ifdef _WIN32
        if (spawned.value().pid > 0 && processExited(spawned.value().pid)) {
            if (alive(connection.home, connection.info)) {
                connection.ephemeral = false; // 并发启动的常驻 daemon 接管了状态目录
                return connection;
            }
            break;
        }
#endif
    }
    const auto tail = logTail(connection.home);
    return makeError(ErrorCode::daemon_unavailable, "The nlk daemon did not start",
                     tail.empty() ? "See daemon.log in the NetherLink state directory" : "daemon.log: " + tail);
}

Result<DaemonConnection> ensureDaemon(const Context& context, const bool autostart) {
    auto result = connectDaemon(context, autostart);
    if (result && result.value().info.activity && context.onConnected) context.onConnected(result.value().info);
    return result;
}

host::ControlResponse callDaemon(
    const DaemonConnection& daemon, const std::string& method, const json& params, const std::chrono::milliseconds timeout
) {
    return host::controlCall(daemon.info.port, daemon.info.token, method, params, timeout);
}

void stopEphemeralDaemon(const DaemonConnection& daemon) {
    if (!daemon.ephemeral) {
        return;
    }
    (void)callDaemon(daemon, "daemon.stop", json::object(), 5s);
#ifdef _WIN32
    if (daemon.info.pid <= 0) {
        return;
    }
    // 等待 daemon 完成优雅关闭（含回复排空与清理 daemon.json），避免宿主作业提前强杀。
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline && !processExited(daemon.info.pid)) {
        std::this_thread::sleep_for(25ms);
    }
#endif
}

int runDaemonForeground(const Context& context, std::ostream& out, std::ostream& err) {
#ifndef _WIN32
    // daemon.json and trusted.json contain credentials. Set before creating files or starting workers.
    umask(0077);
#endif
    host::DaemonOptions options;
    options.home    = homeFor(context);
    options.version = NETHERLINK_VERSION;
    const auto listen = link::parseEndpoint(env(context, "NLK_LISTEN").value_or("nl+tcp://0.0.0.0:47100"));
    if (!listen) {
        err << "nlk daemon: invalid NLK_LISTEN: " << listen.error().message << '\n';
        return 2;
    }
    options.listen = listen.value();

    // 同一个状态目录只跑一个 daemon
    host::DaemonInfo existing;
    if (alive(options.home, existing)) {
        out << json{{"ok", true}, {"running", true}, {"pid", existing.pid}, {"note", "a daemon is already running"}}.dump() << '\n';
        return 0;
    }

#ifdef _WIN32
    struct Shared {
        std::mutex                 mutex;
        std::atomic<host::Daemon*> daemon{nullptr}; // 取消回调在窗口的 UI 线程上读它，不能拿 mutex（关窗会等 UI 线程）
        std::unique_ptr<ui::PairingWindow> window;
        ui::PairingView                    view;
    };
    auto shared = std::make_shared<Shared>();
    // 配对窗口：nlk 的输出只给 AI 看，要让人看到的配对码和二维码由 daemon 在桌面上弹窗展示
    options.onPairingOpened = [shared](const json& pairing) {
        std::lock_guard lock(shared->mutex);
        shared->window.reset();
        shared->view.pcName    = pairing.value("pc_name", "");
        shared->view.address   = pairing.value("address", "");
        shared->view.code      = pairing.value("code", "");
        shared->view.pairUri   = pairing.value("uri", "");
        shared->view.remaining = std::chrono::seconds(pairing.value("expires_in_s", 300));
        shared->view.state     = ui::PairingState::waiting;
        shared->view.deviceName.clear();
        auto window = ui::PairingWindow::open(shared->view, ui::Theme::system, [shared] {
            if (auto* daemon = shared->daemon.load(); daemon != nullptr) {
                daemon->cancelPairing();
            }
        });
        if (window) {
            shared->window = std::move(window).value();
        }
    };
    options.onPairingUpdated = [shared](const std::string& state, const std::string& deviceName) {
        std::lock_guard lock(shared->mutex);
        if (!shared->window) {
            return;
        }
        if (state == "paired") {
            shared->view.state      = ui::PairingState::paired;
            shared->view.deviceName = deviceName;
            shared->window->update(shared->view);
        } else if (state == "cancelled") {
            shared->window->close();
        } else {
            shared->view.state = ui::PairingState::expired;
            shared->window->update(shared->view);
        }
    };
#endif

    auto daemon = host::Daemon::create(std::move(options));
#ifdef _WIN32
    shared->daemon = daemon.get();
#endif
    if (auto started = daemon->start(); !started) {
        const auto& error = started.error();
        err << "nlk daemon: " << error.message << (error.hint.empty() ? "" : " (" + error.hint + ")") << '\n';
        return 3;
    }
    if (context.json) {
        out << json{{"ok", true}, {"event", "started"}, {"pid", daemon->info().pid}, {"port", daemon->info().port}}.dump() << '\n';
        out.flush();
    }
    daemon->run();
#ifdef _WIN32
    shared->daemon = nullptr;
    std::unique_ptr<ui::PairingWindow> window;
    {
        std::lock_guard lock(shared->mutex);
        window = std::move(shared->window);
    }
    window.reset();
#endif
    return 0;
}

} // namespace nl::cli
