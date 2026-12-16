#include "netherlink/host/adb.hpp"

#include <algorithm>
#include <sstream>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cstdio>
#endif

namespace nl::host::adb {

namespace fs   = std::filesystem;
using json     = nlohmann::json;
using Clock    = std::chrono::steady_clock;

namespace {

fs::path fromUtf8(const std::string& text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

std::string toUtf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

std::string trim(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return std::string(text.substr(begin, end - begin + 1));
}

std::vector<std::string> lines(std::string_view text) {
    std::vector<std::string> result;
    std::size_t              begin = 0;
    while (begin <= text.size()) {
        const auto end = std::min(text.find('\n', begin), text.size());
        result.push_back(trim(text.substr(begin, end - begin)));
        begin = end + 1;
    }
    return result;
}

std::string firstLine(const std::string& text) {
    for (const auto& line : lines(text)) {
        if (!line.empty()) {
            return line;
        }
    }
    return {};
}

#ifdef _WIN32
std::wstring widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

// Windows 命令行参数的引号规则（CommandLineToArgvW 的逆过程）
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
#endif

} // namespace

std::vector<Device> parseDevices(const std::string_view output) {
    std::vector<Device> devices;
    for (const auto& line : lines(output)) {
        if (line.empty() || line.rfind("List of devices", 0) == 0 || line.front() == '*' || line.rfind("adb ", 0) == 0) {
            continue;
        }
        const auto split = line.find_first_of(" \t");
        if (split == std::string::npos) {
            continue;
        }
        Device device;
        device.serial = line.substr(0, split);
        device.state  = trim(std::string_view(line).substr(split));
        if (const auto space = device.state.find_first_of(" \t"); space != std::string::npos) {
            device.state.resize(space); // `adb devices -l` 的附加字段
        }
        devices.push_back(std::move(device));
    }
    return devices;
}

bool hasReverse(const std::string_view listOutput, const std::uint16_t port) {
    const auto target = "tcp:" + std::to_string(port);
    for (const auto& line : lines(listOutput)) {
        // 每行形如 "<serial 或 UsbFfs> tcp:47100 tcp:47100"：最后两项是设备端与电脑端
        std::istringstream       words(line);
        std::vector<std::string> parts;
        for (std::string word; words >> word;) {
            parts.push_back(word);
        }
        if (parts.size() >= 2 && parts[parts.size() - 2] == target && parts.back() == target) {
            return true;
        }
    }
    return false;
}

std::optional<fs::path> findAdb(const std::function<std::optional<std::string>(std::string_view)>& env) {
#ifdef _WIN32
    constexpr const char* kName = "adb.exe";
    constexpr char        kSeparator = ';';
#else
    constexpr const char* kName = "adb";
    constexpr char        kSeparator = ':';
#endif
    std::error_code ignored;
    const auto      usable = [&](const fs::path& path) { return !path.empty() && fs::is_regular_file(path, ignored); };
    if (const auto explicitPath = env("NLK_ADB"); explicitPath && !explicitPath->empty()) {
        return usable(fromUtf8(*explicitPath)) ? std::optional<fs::path>(fromUtf8(*explicitPath)) : std::nullopt;
    }
    if (const auto path = env("PATH")) {
        std::size_t begin = 0;
        while (begin <= path->size()) {
            const auto end = std::min(path->find(kSeparator, begin), path->size());
            auto       dir = trim(std::string_view(*path).substr(begin, end - begin));
            if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') {
                dir = dir.substr(1, dir.size() - 2);
            }
            if (!dir.empty() && usable(fromUtf8(dir) / kName)) {
                return fromUtf8(dir) / kName;
            }
            begin = end + 1;
        }
    }
    for (const char* variable : {"ANDROID_HOME", "ANDROID_SDK_ROOT"}) {
        if (const auto sdk = env(variable); sdk && !sdk->empty() && usable(fromUtf8(*sdk) / "platform-tools" / kName)) {
            return fromUtf8(*sdk) / "platform-tools" / kName;
        }
    }
    if (const auto local = env("LOCALAPPDATA"); local && !local->empty()) {
        const auto candidate = fromUtf8(*local) / "Android" / "Sdk" / "platform-tools" / kName;
        if (usable(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

std::string shellQuote(const std::string_view text) {
    std::string quoted = "'";
    for (const char c : text) {
        if (c == '\'') {
            quoted += "'\\''";
        } else {
            quoted += c;
        }
    }
    quoted += '\'';
    return quoted;
}

Result<RunResult> run(const fs::path& adb, const std::vector<std::string>& args, const std::chrono::milliseconds timeout) {
#ifdef _WIN32
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE              readPipe  = nullptr;
    HANDLE              writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &inherit, 0)) {
        return makeError(ErrorCode::internal_error, "Cannot create a pipe for adb");
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);

    // 只让子进程继承这两个句柄：adb 第一次运行会拉起常驻的 adb server，
    // 它若继承了 daemon 的监听套接字，daemon 退出后端口仍被占用
    SIZE_T attributeSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
    std::vector<unsigned char> attributeBuffer(attributeSize);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
    HANDLE inherited[2] = {writePipe, nul};
    const bool listReady = InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize)
                        && UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                     sizeof(HANDLE) * (nul != INVALID_HANDLE_VALUE ? 2 : 1), nullptr, nullptr);

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb         = sizeof(startup);
    startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput  = nul != INVALID_HANDLE_VALUE ? nul : nullptr;
    startup.StartupInfo.hStdOutput = writePipe;
    startup.StartupInfo.hStdError  = writePipe;
    startup.lpAttributeList        = listReady ? attributes : nullptr;

    std::wstring line;
    appendArgument(line, adb.wstring());
    for (const auto& argument : args) {
        appendArgument(line, widen(argument));
    }
    PROCESS_INFORMATION process{};
    const DWORD flags = CREATE_NO_WINDOW | (listReady ? EXTENDED_STARTUPINFO_PRESENT : 0);
    const BOOL  created = CreateProcessW(adb.wstring().c_str(), line.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr,
                                         &startup.StartupInfo, &process);
    if (listReady) {
        DeleteProcThreadAttributeList(attributes);
    }
    CloseHandle(writePipe); // 自己不写；子进程退出后这一端才会全部关闭
    if (nul != INVALID_HANDLE_VALUE) {
        CloseHandle(nul);
    }
    if (!created) {
        CloseHandle(readPipe);
        return makeError(ErrorCode::transport_not_available, "Cannot run " + toUtf8(adb), "Check NLK_ADB or the Android platform-tools install");
    }
    CloseHandle(process.hThread);

    RunResult  result;
    const auto deadline = Clock::now() + timeout;
    const auto drain    = [&] {
        DWORD available = 0;
        while (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
            char  buffer[4096];
            DWORD read = 0;
            if (!ReadFile(readPipe, buffer, std::min<DWORD>(available, sizeof(buffer)), &read, nullptr) || read == 0) {
                break;
            }
            result.output.append(buffer, read);
        }
    };
    bool finished = false;
    while (!finished) {
        drain();
        // 不等管道关闭：adb server 是常驻子进程，可能一直持有管道的写端
        finished = WaitForSingleObject(process.hProcess, 20) == WAIT_OBJECT_0;
        if (!finished && Clock::now() > deadline) {
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, 1000);
            CloseHandle(process.hProcess);
            CloseHandle(readPipe);
            return makeError(ErrorCode::timeout, "adb did not finish in time: adb " + (args.empty() ? std::string() : args.front()));
        }
    }
    drain();
    DWORD exitCode = 0;
    GetExitCodeProcess(process.hProcess, &exitCode);
    result.exitCode = static_cast<int>(exitCode);
    CloseHandle(process.hProcess);
    CloseHandle(readPipe);
    return result;
#else
    (void)timeout;
    std::string command = shellQuote(adb.string());
    for (const auto& argument : args) {
        command += ' ' + shellQuote(argument);
    }
    command += " 2>&1";
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) {
        return makeError(ErrorCode::transport_not_available, "Cannot run " + adb.string());
    }
    RunResult result;
    char      buffer[4096];
    while (const auto read = fread(buffer, 1, sizeof(buffer), pipe)) {
        result.output.append(buffer, read);
    }
    const int status = pclose(pipe);
    result.exitCode  = status;
    return result;
#endif
}

// ---- ReverseKeeper ------------------------------------------------------------

ReverseKeeper::ReverseKeeper(Options options) : options_(std::move(options)) {
    thread_ = std::thread([this] { loop(); });
}

ReverseKeeper::~ReverseKeeper() {
    stop(false);
}

void ReverseKeeper::stop(const bool removeReverse) {
    {
        std::lock_guard lock(mutex_);
        if (stopping_) {
            return;
        }
        stopping_     = true;
        removeOnStop_ = removeReverse;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

json ReverseKeeper::status() const {
    std::lock_guard lock(mutex_);
    json devices = json::array();
    for (const auto& device : devices_) {
        json item{{"serial", device.serial}, {"state", device.state}, {"reverse", reversed_.count(device.serial) > 0}};
        if (const auto info = deviceInfo_.find(device.serial); info != deviceInfo_.end() && info->contains("error")) {
            item["error"] = info->at("error");
        }
        devices.push_back(std::move(item));
    }
    return {{"adb", toUtf8(options_.adb)}, {"port", options_.port}, {"devices", std::move(devices)},
            {"last_error", lastError_.empty() ? json(nullptr) : json(lastError_)}};
}

void ReverseKeeper::post(std::function<void(ReverseKeeper&)> task) {
    {
        std::lock_guard lock(mutex_);
        tasks_.push_back(std::move(task));
    }
    wake_.notify_all();
}

Result<RunResult> ReverseKeeper::runAdb(const std::vector<std::string>& args, const std::chrono::milliseconds timeout) {
    return run(options_.adb, args, timeout);
}

Result<std::vector<Device>> ReverseKeeper::refresh() {
    // 第一次调用会拉起 adb server，可能要几秒
    auto listed = runAdb({"devices"}, std::chrono::seconds(15));
    if (!listed) {
        std::lock_guard lock(mutex_);
        lastError_ = listed.error().message;
        return std::move(listed).error();
    }
    if (listed.value().exitCode != 0) {
        auto error = makeError(ErrorCode::internal_error, "adb devices failed: " + firstLine(listed.value().output));
        std::lock_guard lock(mutex_);
        lastError_ = error.message;
        return error;
    }
    auto devices = parseDevices(listed.value().output);
    std::lock_guard lock(mutex_);
    lastError_.clear();
    devices_ = devices;
    // 拔掉的设备：下次插上要重新建立 reverse
    for (auto it = reversed_.begin(); it != reversed_.end();) {
        const bool present = std::any_of(devices_.begin(), devices_.end(), [&](const Device& d) {
            return d.serial == *it && d.state == "device";
        });
        it = present ? std::next(it) : reversed_.erase(it);
    }
    return devices;
}

void ReverseKeeper::setDeviceInfo(const std::string& serial, const bool reverse, const std::string& error) {
    std::lock_guard lock(mutex_);
    if (reverse) {
        reversed_.insert(serial);
    } else {
        reversed_.erase(serial);
    }
    json info{{"reverse", reverse}};
    if (!error.empty()) {
        info["error"] = error;
    }
    deviceInfo_[serial] = std::move(info);
}

Result<void> ReverseKeeper::ensureReverse(const std::string& serial) {
    const auto port = std::to_string(options_.port);
    auto       list = runAdb({"-s", serial, "reverse", "--list"}, std::chrono::seconds(10));
    if (list && list.value().exitCode == 0 && hasReverse(list.value().output, options_.port)) {
        setDeviceInfo(serial, true, {});
        return {};
    }
    auto added = runAdb({"-s", serial, "reverse", "tcp:" + port, "tcp:" + port}, std::chrono::seconds(10));
    if (!added) {
        setDeviceInfo(serial, false, added.error().message);
        return std::move(added).error();
    }
    if (added.value().exitCode != 0) {
        auto message = firstLine(added.value().output);
        setDeviceInfo(serial, false, message);
        return makeError(ErrorCode::internal_error, "adb reverse failed on " + serial + ": " + message);
    }
    setDeviceInfo(serial, true, {});
    if (options_.log) {
        options_.log("usb: adb reverse tcp:" + port + " on " + serial);
    }
    return {};
}

void ReverseKeeper::tick() {
    auto devices = refresh();
    if (!devices) {
        return;
    }
    // 每 10 轮（约 30 秒）重新核对一次已建立的 reverse：adb server 重启后它们会消失
    const bool recheck = ++ticks_ % 10 == 0;
    for (const auto& device : devices.value()) {
        if (device.state != "device") {
            continue;
        }
        bool known = false;
        {
            std::lock_guard lock(mutex_);
            known = reversed_.count(device.serial) > 0;
        }
        if (!known || recheck) {
            (void)ensureReverse(device.serial);
        }
    }
}

void ReverseKeeper::loop() {
    auto next = Clock::now();
    while (true) {
        std::function<void(ReverseKeeper&)> task;
        {
            std::unique_lock lock(mutex_);
            wake_.wait_until(lock, next, [this] { return stopping_ || !tasks_.empty(); });
            if (stopping_) {
                break;
            }
            if (!tasks_.empty()) {
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
        }
        if (task) {
            task(*this);
            continue;
        }
        tick();
        next = Clock::now() + options_.interval;
    }
    bool remove = false;
    std::vector<std::string> serials;
    {
        std::lock_guard lock(mutex_);
        remove = removeOnStop_;
        serials.assign(reversed_.begin(), reversed_.end());
        // 没执行的任务直接丢弃：它们的回调里会发现 keeper 已停止（由调用方处理超时）
        tasks_.clear();
    }
    if (remove) {
        const auto port = std::to_string(options_.port);
        for (const auto& serial : serials) {
            (void)runAdb({"-s", serial, "reverse", "--remove", "tcp:" + port}, std::chrono::seconds(5));
        }
    }
}

} // namespace nl::host::adb
