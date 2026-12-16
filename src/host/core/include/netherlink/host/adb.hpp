#pragma once

#include "netherlink/common/error.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace nl::host::adb {

// USB 路线（可选）：用 adb reverse 把手机上的 127.0.0.1:<端口> 转到电脑的 daemon。
// 手机端每次重连都先试这个回环端点（见 agent 的 PcLink），所以线插着、reverse 在时自动走 USB，拔掉后回到局域网。
// 只用用户自己的 adb（不随 NetherLink 分发），默认关闭：用户 `nlk usb on` 之后 daemon 才会调用 adb。

struct Device {
    std::string serial;
    std::string state; // device | unauthorized | offline | ...

    friend bool operator==(const Device&, const Device&) = default;
};

// `adb devices` 的输出 → 设备列表（忽略表头、空行与 * daemon started * 之类的提示）
[[nodiscard]] std::vector<Device> parseDevices(std::string_view output);

// `adb reverse --list` 的输出里是否已有 tcp:<port> → tcp:<port>
[[nodiscard]] bool hasReverse(std::string_view listOutput, std::uint16_t port);

// 找 adb：环境变量 NLK_ADB，PATH，ANDROID_HOME / ANDROID_SDK_ROOT 的 platform-tools，
// 最后是 Android Studio 的默认位置（%LOCALAPPDATA%\Android\Sdk\platform-tools）。
[[nodiscard]] std::optional<std::filesystem::path> findAdb(
    const std::function<std::optional<std::string>(std::string_view)>& env
);

// 设备 shell 里的单引号字面量：URI 里的 & 和 ? 不能让设备上的 sh 解释
[[nodiscard]] std::string shellQuote(std::string_view text);

struct RunResult {
    int         exitCode = 0;
    std::string output; // stdout 与 stderr 合并
};

// 运行 adb（不弹控制台窗口，子进程只继承输出管道），超时后结束它。
[[nodiscard]] Result<RunResult> run(
    const std::filesystem::path& adb, const std::vector<std::string>& args, std::chrono::milliseconds timeout
);

// daemon 持有：工作线程定期列出设备，给每台在线的设备建立 adb reverse tcp:<port> tcp:<port>；
// 设备重插、adb 重启后 reverse 会丢失，所以周期性检查并补上。其他 adb 操作（例如发送 USB 配对请求）
// 也排到这个线程上执行，不阻塞 daemon 的 io 线程。
class ReverseKeeper {
public:
    struct Options {
        std::filesystem::path                  adb;
        std::uint16_t                          port = 47100;
        std::chrono::milliseconds              interval{3'000};
        std::function<void(const std::string&)> log;
    };

    explicit ReverseKeeper(Options options);
    ~ReverseKeeper();
    ReverseKeeper(const ReverseKeeper&)            = delete;
    ReverseKeeper& operator=(const ReverseKeeper&) = delete;

    // 停止工作线程；removeReverse 时撤掉自己建立的 reverse（nlk usb off）
    void stop(bool removeReverse);

    // {adb, port, devices:[{serial, state, reverse, error}], last_error}
    [[nodiscard]] nlohmann::json status() const;

    // 在工作线程上执行（按顺序）。任务里可以调用 run / refresh / ensureReverse。
    void post(std::function<void(ReverseKeeper&)> task);

    // 以下只在工作线程上调用
    Result<RunResult>      runAdb(const std::vector<std::string>& args, std::chrono::milliseconds timeout);
    Result<std::vector<Device>> refresh();                       // 重新列出设备并更新状态
    Result<void>           ensureReverse(const std::string& serial); // 没有就建立

    [[nodiscard]] const Options& options() const noexcept { return options_; }

private:
    void loop();
    void tick();
    void setDeviceInfo(const std::string& serial, bool reverse, const std::string& error);

    Options                                       options_;
    mutable std::mutex                            mutex_;
    std::condition_variable                       wake_;
    std::deque<std::function<void(ReverseKeeper&)>> tasks_;
    bool                                          stopping_      = false;
    bool                                          removeOnStop_  = false;
    std::vector<Device>                           devices_;
    std::set<std::string>                         reversed_; // 已确认建立了 reverse 的设备
    nlohmann::json                                deviceInfo_ = nlohmann::json::object(); // serial → {reverse, error}
    std::string                                   lastError_;
    unsigned                                      ticks_ = 0;
    std::thread                                   thread_;
};

} // namespace nl::host::adb
