#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>

#include "netherlink/agent/pc_link.hpp"
#include "netherlink/link/endpoint.hpp"
#include "netherlink/link/transport_registry.hpp"
#include "test_support.hpp"

#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

std::wstring widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

void appendArgument(std::wstring& line, const std::wstring& argument) {
    if (!line.empty()) {
        line += L' ';
    }
    if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        line += argument;
        return;
    }
    line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : argument) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') {
            line.append(backslashes * 2 + 1, L'\\');
        } else {
            line.append(backslashes, L'\\');
        }
        backslashes = 0;
        line += c;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

std::uint16_t pickFreeLoopbackPort() {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return 0;
    }
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        WSACleanup();
        return 0;
    }
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;
    std::uint16_t port   = 0;
    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        int len = sizeof(addr);
        if (getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            port = ntohs(addr.sin_port);
        }
    }
    closesocket(sock);
    WSACleanup();
    return port;
}

struct ProcessResult {
    DWORD       exitCode = 1;
    std::string stdoutText;
    std::string stderrText;
    long long   elapsedMs = 0;
};

struct UniqueHandle {
    HANDLE value = nullptr;
    ~UniqueHandle() { reset(); }
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) : value(h) {}
    UniqueHandle(const UniqueHandle&)            = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept : value(other.value) { other.value = nullptr; }
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset(other.value);
            other.value = nullptr;
        }
        return *this;
    }

    void reset(HANDLE next = nullptr) {
        if (value != nullptr && value != INVALID_HANDLE_VALUE) {
            CloseHandle(value);
        }
        value = next;
    }
};

struct ScopedEnvVar {
    std::wstring                name;
    std::optional<std::wstring> previous;

    ScopedEnvVar(const wchar_t* key, const wchar_t* value) : name(key) {
        const DWORD needed = GetEnvironmentVariableW(key, nullptr, 0);
        if (needed > 0) {
            std::wstring saved(needed, L'\0');
            const DWORD  got = GetEnvironmentVariableW(key, saved.data(), needed);
            saved.resize(got);
            previous = std::move(saved);
        }
        SetEnvironmentVariableW(key, value);
    }

    ~ScopedEnvVar() { SetEnvironmentVariableW(name.c_str(), previous ? previous->c_str() : nullptr); }

    ScopedEnvVar(const ScopedEnvVar&)            = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
};

std::string readPipeAll(HANDLE pipe, const std::function<void(const std::string&)>& onChunk = {}) {
    std::string out;
    char        buffer[4096];
    DWORD       read = 0;
    while (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        out.append(buffer, read);
        if (onChunk) {
            onChunk(out);
        }
    }
    return out;
}

std::string readFileText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(in), {});
}

class PairingPhone {
public:
    PairingPhone(
        const nl::link::Endpoint& pc, std::string token, std::string deviceId = "phone0000000000001",
        std::string deviceName = "Test Phone", const std::chrono::milliseconds statusDelay = 80ms
    )
        : work_(asio::make_work_guard(io_)), thread_([this] { io_.run(); }) {
        registry_ = std::make_unique<nl::link::TransportRegistry>(nl::link::makeDefaultTransportRegistry(io_));
        auto methods = std::make_shared<nl::link::RpcMethodTable>();
        (*methods)["agent.status"] = [this, statusDelay](const json&, const nl::link::RpcReply& reply) {
            if (statusDelay.count() > 0) {
                auto timer = std::make_shared<asio::steady_timer>(io_, statusDelay);
                timer->async_wait([timer, reply](const asio::error_code& error) {
                    if (!error) {
                        reply(json{{"state", {{"game", {{"phase", "none"}}}}}});
                    }
                });
                return;
            }
            reply(json{{"state", {{"game", {{"phase", "none"}}}}}});
        };
        nl::agent::PcLinkOptions options;
        options.endpoints  = {pc};
        options.token      = std::move(token);
        options.deviceId   = std::move(deviceId);
        options.deviceName = std::move(deviceName);
        options.minBackoff = 100ms;
        link_ = nl::agent::PcLink::create(io_, *registry_, options, methods);
        call([this] {
            link_->start();
            return 0;
        });
    }

    ~PairingPhone() {
        call([this] {
            link_->stop();
            return 0;
        });
        work_.reset();
        io_.stop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    std::optional<std::string> takeIssuedToken() {
        return call([this] { return link_->takeIssuedToken(); });
    }

    json status() {
        return call([this] { return link_->status(); });
    }

private:
    template <class F>
    auto call(F function) {
        std::promise<decltype(function())> promise;
        auto                               future = promise.get_future();
        asio::post(io_, [&] { promise.set_value(function()); });
        return future.get();
    }

    asio::io_context                                           io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::thread                                                thread_;
    std::unique_ptr<nl::link::TransportRegistry>               registry_;
    std::shared_ptr<nl::agent::PcLink>                         link_;
};

UniqueHandle makeJob(const DWORD limitFlags) {
    UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
    CHECK(job.value != nullptr);
    if (job.value != nullptr && limitFlags != 0) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = limitFlags;
        CHECK(SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) != FALSE);
    }
    return job;
}

struct JobRunOptions {
    DWORD                                 outerFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    std::optional<DWORD>                  innerFlags; // 有值时构造嵌套作业：outer -> inner -> nlk.exe
    DWORD                                 timeoutMs = 30000;
    std::function<void(const std::string&)> onStderrChunk;
};

struct TestEnv {
    fs::path      nlkExe;
    fs::path      home;
    std::uint16_t port = 0;

    explicit TestEnv(fs::path exe) : nlkExe(std::move(exe)) {
        home = fs::temp_directory_path()
             / ("nlk-win-cli-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(home);
        port = pickFreeLoopbackPort();
    }

    ~TestEnv() {
        std::error_code ignored;
        fs::remove_all(home, ignored);
    }

    void applyEnv() const {
        SetEnvironmentVariableW(L"NLK_HOME", home.wstring().c_str());
        const auto listen = widen("nl+tcp://127.0.0.1:" + std::to_string(port));
        SetEnvironmentVariableW(L"NLK_LISTEN", listen.c_str());
        SetEnvironmentVariableW(L"NLK_JSON", nullptr);
    }

    ProcessResult runInJob(const std::vector<std::string>& args, const JobRunOptions& options = {}) const {
        applyEnv();

        UniqueHandle outerJob = makeJob(options.outerFlags);
        UniqueHandle innerJob;
        if (options.innerFlags) {
            innerJob = makeJob(*options.innerFlags);
        }

        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE              outRead = nullptr, outWrite = nullptr;
        HANDLE              errRead = nullptr, errWrite = nullptr;
        CHECK(CreatePipe(&outRead, &outWrite, &sa, 0) != FALSE);
        CHECK(CreatePipe(&errRead, &errWrite, &sa, 0) != FALSE);
        CHECK(SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0) != FALSE);
        CHECK(SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0) != FALSE);
        UniqueHandle outR(outRead), outW(outWrite), errR(errRead), errW(errWrite);

        STARTUPINFOW si{};
        si.cb         = sizeof(si);
        si.dwFlags    = STARTF_USESTDHANDLES;
        si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = outW.value;
        si.hStdError  = errW.value;

        std::wstring cmd;
        appendArgument(cmd, nlkExe.wstring());
        for (const auto& arg : args) {
            appendArgument(cmd, widen(arg));
        }

        PROCESS_INFORMATION pi{};
        const auto          started = std::chrono::steady_clock::now();
        const BOOL          ok      = CreateProcessW(nlkExe.wstring().c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                                     CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &si, &pi);
        outW.reset();
        errW.reset();

        ProcessResult result;
        CHECK(ok != FALSE);
        if (!ok) {
            return result;
        }
        UniqueHandle proc(pi.hProcess), th(pi.hThread);
        CHECK(AssignProcessToJobObject(outerJob.value, proc.value) != FALSE);
        if (innerJob.value != nullptr) {
            CHECK(AssignProcessToJobObject(innerJob.value, proc.value) != FALSE);
        }
        CHECK(ResumeThread(th.value) != static_cast<DWORD>(-1));

        std::thread outReader([&] { result.stdoutText = readPipeAll(outR.value); });
        std::thread errReader([&] { result.stderrText = readPipeAll(errR.value, options.onStderrChunk); });
        const DWORD waited = WaitForSingleObject(proc.value, options.timeoutMs);
        CHECK(waited == WAIT_OBJECT_0);
        if (waited != WAIT_OBJECT_0) {
            TerminateJobObject(outerJob.value, 1);
            WaitForSingleObject(proc.value, 5000);
        }
        outReader.join();
        errReader.join();
        GetExitCodeProcess(proc.value, &result.exitCode);
        result.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        // outerJob 关闭时清理掉仍在作业内的任何残留子进程，模拟 AI agent runner 行为
        return result;
    }

    ProcessResult runInKillOnCloseJob(const std::vector<std::string>& args) const {
        return runInJob(args);
    }
};

json parseSingleJson(const ProcessResult& result) {
    CHECK(result.stderrText.empty());
    CHECK(!result.stdoutText.empty() && result.stdoutText.back() == '\n');
    auto parsed = json::parse(result.stdoutText, nullptr, false);
    CHECK(parsed.is_object());
    return parsed;
}

void killOnCloseJobAvoidsFlashingPairingWindow(const fs::path& nlkExe) {
    TestEnv env(nlkExe);
    CHECK(env.port != 0);

    // 1. `nlk daemon start` 不能在退出即杀的作业里谎称 running: true
    {
        const auto res = env.runInKillOnCloseJob({"daemon", "start", "--json"});
        CHECK(res.exitCode == 3);
        const auto body = parseSingleJson(res);
        CHECK(body["ok"] == false);
        CHECK(body["error"]["code"] == "daemon_unavailable");
        const auto status = parseSingleJson(env.runInKillOnCloseJob({"daemon", "status", "--json"}));
        CHECK(status["data"]["running"] == false);
    }

    // 2. `nlk pair` / `nlk status` 在退出即杀的作业里不能打开即闪退的二维码窗口
    {
        const auto res = env.runInKillOnCloseJob({"pair", "--json"});
        CHECK(res.exitCode == 3);
        const auto body = parseSingleJson(res);
        CHECK(body["error"]["code"] == "daemon_unavailable");
        CHECK(body["error"]["then"] == "nlk pair --wait");
    }
    {
        const auto res = env.runInKillOnCloseJob({"pair", "--usb", "--json"});
        CHECK(res.exitCode == 3);
        const auto body = parseSingleJson(res);
        CHECK(body["error"]["code"] == "daemon_unavailable");
        CHECK(body["error"]["then"] == "nlk pair --usb --wait");
    }
    {
        const auto res = env.runInKillOnCloseJob({"status", "--json"});
        CHECK(res.exitCode == 3);
        const auto body = parseSingleJson(res);
        CHECK(body["error"]["code"] == "daemon_unavailable");
        CHECK(body["error"]["then"] == "nlk pair --wait");
    }

    const auto logText = readFileText(env.home / "daemon.log");
    CHECK(logText.find("pairing started") == std::string::npos);
}

void nestedJobObjectsAreDetectedAsEphemeral(const fs::path& nlkExe) {
    // 场景 A：外层 KILL_ON_JOB_CLOSE（禁止脱离），内层 BREAKAWAY_OK（CreateProcessW 会成功脱离内层但仍落入外层）
    {
        TestEnv env(nlkExe);
        CHECK(env.port != 0);
        JobRunOptions nestedBreakaway;
        nestedBreakaway.outerFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        nestedBreakaway.innerFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;

        const auto startRes = env.runInJob({"daemon", "start", "--json"}, nestedBreakaway);
        CHECK(startRes.exitCode == 3);
        CHECK(parseSingleJson(startRes)["error"]["code"] == "daemon_unavailable");

        const auto pairRes = env.runInJob({"pair", "--json"}, nestedBreakaway);
        CHECK(pairRes.exitCode == 3);
        const auto pairBody = parseSingleJson(pairRes);
        CHECK(pairBody["error"]["code"] == "daemon_unavailable");
        CHECK(pairBody["error"]["then"] == "nlk pair --wait");
        CHECK(readFileText(env.home / "daemon.log").find("pairing started") == std::string::npos);
    }

    // 场景 B：外层 KILL_ON_JOB_CLOSE（禁止脱离），内层无 BREAKAWAY_OK 也无 KILL_ON_JOB_CLOSE
    {
        TestEnv env(nlkExe);
        CHECK(env.port != 0);
        JobRunOptions nestedPlain;
        nestedPlain.outerFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        nestedPlain.innerFlags = 0;

        const auto startRes = env.runInJob({"daemon", "start", "--json"}, nestedPlain);
        CHECK(startRes.exitCode == 3);
        CHECK(parseSingleJson(startRes)["error"]["code"] == "daemon_unavailable");
    }
}

void waitModeKeepsPairingWindowAliveInJob(const fs::path& nlkExe) {
    TestEnv env(nlkExe);
    CHECK(env.port != 0);

    const auto res = env.runInKillOnCloseJob({"pair", "--wait", "--timeout", "0.6", "--json"});
    CHECK(res.exitCode == 5);
    CHECK(res.elapsedMs >= 450);
    const auto body = parseSingleJson(res);
    CHECK(body["ok"] == false);
    CHECK(body["error"]["code"] == "timeout");
    CHECK(body["error"]["then"] == "nlk pair --wait");
    // 临时 daemon 已关闭配对，错误载荷不能继续暴露作废的 code / uri
    CHECK(!body.contains("data") || (!body["data"].contains("uri") && !body["data"].contains("code")));

    const auto logText = readFileText(env.home / "daemon.log");
    CHECK(logText.find("pairing started") != std::string::npos);
    CHECK(!fs::exists(env.home / "daemon.json"));

    const auto status = parseSingleJson(env.runInKillOnCloseJob({"daemon", "status", "--json"}));
    CHECK(status["data"]["running"] == false);
}

void waitModeUsbMissingAdbDoesNotOpenPairingWindow(const fs::path& nlkExe) {
    TestEnv env(nlkExe);
    CHECK(env.port != 0);
    ScopedEnvVar noAdb(L"NLK_ADB", L"C:\\no_such_adb_for_netherlink_tests.exe");

    const auto res = env.runInKillOnCloseJob({"pair", "--usb", "--wait", "--json"});
    CHECK(res.exitCode == 10);
    const auto body = parseSingleJson(res);
    CHECK(body["ok"] == false);
    CHECK(body["error"]["code"] == "needs_user_action");
    CHECK(body["error"]["then"] == "nlk pair --usb --wait");
    CHECK(!body["data"].contains("uri"));
    CHECK(!body["data"].contains("code"));
    CHECK(!body["data"].contains("pairing_id"));
    CHECK(readFileText(env.home / "daemon.log").find("pairing started") == std::string::npos);
}

void waitModeSucceedsInKillOnCloseJobAndDeliversToken(const fs::path& nlkExe) {
    TestEnv env(nlkExe);
    CHECK(env.port != 0);

    std::unique_ptr<PairingPhone> phone;
    const nl::link::Endpoint      pc = nl::link::parseEndpoint("nl+tcp://127.0.0.1:" + std::to_string(env.port)).value();

    JobRunOptions options;
    options.onStderrChunk = [&](const std::string& accumulated) {
        if (phone) {
            return;
        }
        std::smatch match;
        if (std::regex_search(accumulated, match, std::regex(R"(\(code (\d{6})\))"))) {
            // 故意让 agent.status 延迟 80ms，确保只有在手机收到 link.hello token 并完成状态确认后才关闭临时 daemon
            phone = std::make_unique<PairingPhone>(pc, match[1].str(), "phone0000000000001", "Test Phone", 80ms);
        }
    };

    const auto res = env.runInJob({"pair", "--wait", "--timeout", "10"}, options);
    CHECK(res.exitCode == 0);
    CHECK(res.stdoutText.find("paired Test Phone (phone0000000000001)") != std::string::npos);
    CHECK(phone != nullptr);
    const auto issued = phone ? phone->takeIssuedToken() : std::nullopt;
    CHECK(issued.has_value() && !issued->empty());
    // 临时 daemon 优雅退出后应清理 daemon.json，同时 trusted.json 保留已配对设备
    CHECK(!fs::exists(env.home / "daemon.json"));
    const auto trusted = json::parse(readFileText(env.home / "trusted.json"), nullptr, false);
    CHECK(trusted.is_array() && trusted.size() == 1);
    CHECK(trusted.is_array() && trusted[0].value("token", "") == issued.value_or(""));
    phone.reset();

    // 使用手机收到的长期 token 可以重新连接（验证无配对脑裂）
    PairingPhone reconnected(pc, issued.value_or(""), "phone0000000000001", "Test Phone", 0ms);
    const auto   waitRes = env.runInKillOnCloseJob({"wait", "device", "--timeout", "5", "--json"});
    CHECK(waitRes.exitCode == 0);
    const auto waitBody = parseSingleJson(waitRes);
    CHECK(waitBody["ok"] == true);
    CHECK(waitBody["data"]["device"]["id"] == "phone0000000000001");
}

void persistentDaemonAllowsNormalPairingFromJob(const fs::path& nlkExe) {
    TestEnv env(nlkExe);
    CHECK(env.port != 0);
    env.applyEnv();

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE              outRead = nullptr, outWrite = nullptr;
    CHECK(CreatePipe(&outRead, &outWrite, &sa, 0) != FALSE);
    CHECK(SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0) != FALSE);
    UniqueHandle outR(outRead), outW(outWrite);

    STARTUPINFOW si{};
    si.cb         = sizeof(si);
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdOutput = outW.value;
    si.hStdError  = outW.value;

    std::wstring cmd;
    appendArgument(cmd, nlkExe.wstring());
    appendArgument(cmd, L"daemon");
    appendArgument(cmd, L"run");
    appendArgument(cmd, L"--json");

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nlkExe.wstring().c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &si, &pi);
    outW.reset();
    CHECK(ok != FALSE);
    if (!ok) {
        return;
    }
    UniqueHandle proc(pi.hProcess), th(pi.hThread);

    std::string firstLine;
    char        ch   = 0;
    DWORD       read = 0;
    while (ReadFile(outR.value, &ch, 1, &read, nullptr) && read == 1) {
        if (ch == '\n') {
            break;
        }
        firstLine.push_back(ch);
    }
    const auto started = json::parse(firstLine, nullptr, false);
    CHECK(started.is_object() && started.value("event", "") == "started");
    std::thread drainOut([&] { (void)readPipeAll(outR.value); });

    // 已有常驻 daemon 时，即使短命令运行在退出即杀的作业内，也能正常打开并保持配对窗口
    const auto pairRes = env.runInKillOnCloseJob({"pair", "--json"});
    CHECK(pairRes.exitCode == 10);
    const auto pairBody = parseSingleJson(pairRes);
    CHECK(pairBody["error"]["code"] == "needs_user_action");
    CHECK(pairBody["data"].value("code", "").size() == 6);

    const auto stopRes = env.runInKillOnCloseJob({"daemon", "stop", "--json"});
    CHECK(stopRes.exitCode == 0);
    const DWORD exited = WaitForSingleObject(proc.value, 5000);
    CHECK(exited == WAIT_OBJECT_0);
    if (exited != WAIT_OBJECT_0) {
        TerminateProcess(proc.value, 1);
        WaitForSingleObject(proc.value, 2000);
    }
    drainOut.join();
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: windows_cli_tests <nlk.exe>\n";
        return 2;
    }
    int      wargc = 0;
    LPWSTR*  wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    fs::path nlkExe = wargc >= 2 ? fs::path(wargv[1]) : fs::path(argv[1]);
    LocalFree(wargv);

    killOnCloseJobAvoidsFlashingPairingWindow(nlkExe);
    nestedJobObjectsAreDetectedAsEphemeral(nlkExe);
    waitModeKeepsPairingWindowAliveInJob(nlkExe);
    waitModeUsbMissingAdbDoesNotOpenPairingWindow(nlkExe);
    waitModeSucceedsInKillOnCloseJobAndDeliversToken(nlkExe);
    persistentDaemonAllowsNormalPairingFromJob(nlkExe);
    return nl::test::finish("windows_cli_tests");
}
