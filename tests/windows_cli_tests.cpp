#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>

#include <nlohmann/json.hpp>

#include "test_support.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

using json = nlohmann::json;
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

std::string narrow(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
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
    ~UniqueHandle() {
        if (value != nullptr && value != INVALID_HANDLE_VALUE) {
            CloseHandle(value);
        }
    }
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) : value(h) {}
    UniqueHandle(const UniqueHandle&)            = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
};

std::string readPipeAll(HANDLE pipe) {
    std::string out;
    char        buffer[4096];
    DWORD       read = 0;
    while (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        out.append(buffer, read);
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

    ProcessResult runInKillOnCloseJob(const std::vector<std::string>& args) const {
        applyEnv();

        UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE              outRead = nullptr, outWrite = nullptr;
        HANDLE              errRead = nullptr, errWrite = nullptr;
        CreatePipe(&outRead, &outWrite, &sa, 0);
        CreatePipe(&errRead, &errWrite, &sa, 0);
        SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);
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
        CloseHandle(outW.value);
        outW.value = nullptr;
        CloseHandle(errW.value);
        errW.value = nullptr;

        ProcessResult result;
        if (!ok) {
            return result;
        }
        UniqueHandle proc(pi.hProcess), th(pi.hThread);
        AssignProcessToJobObject(job.value, proc.value);
        ResumeThread(th.value);

        std::thread outReader([&] { result.stdoutText = readPipeAll(outR.value); });
        std::thread errReader([&] { result.stderrText = readPipeAll(errR.value); });
        WaitForSingleObject(proc.value, 30000);
        outReader.join();
        errReader.join();
        GetExitCodeProcess(proc.value, &result.exitCode);
        result.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        // job 关闭时清理掉仍在作业内的任何残留子进程，模拟 AI agent runner 行为
        return result;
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

    const auto logText = readFileText(env.home / "daemon.log");
    CHECK(logText.find("pairing started") != std::string::npos);

    const auto status = parseSingleJson(env.runInKillOnCloseJob({"daemon", "status", "--json"}));
    CHECK(status["data"]["running"] == false);
}

void persistentDaemonAllowsNormalPairingFromJob(const fs::path& nlkExe) {
    TestEnv env(nlkExe);
    CHECK(env.port != 0);
    env.applyEnv();

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE              outRead = nullptr, outWrite = nullptr;
    CreatePipe(&outRead, &outWrite, &sa, 0);
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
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
    CloseHandle(outW.value);
    outW.value = nullptr;
    CHECK(ok != FALSE);
    if (!ok) {
        return;
    }
    UniqueHandle proc(pi.hProcess), th(pi.hThread);

    std::string firstLine;
    char        ch = 0;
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
    CHECK(WaitForSingleObject(proc.value, 5000) == WAIT_OBJECT_0);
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
    waitModeKeepsPairingWindowAliveInJob(nlkExe);
    persistentDaemonAllowsNormalPairingFromJob(nlkExe);
    return nl::test::finish("windows_cli_tests");
}
