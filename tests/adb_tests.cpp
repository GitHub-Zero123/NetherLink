// USB 路线的 adb 辅助：输出解析、查找 adb、引号与运行外部进程（host::adb）。

#include "netherlink/host/adb.hpp"
#include "test_support.hpp"

#include <chrono>
#include <fstream>
#include <map>

namespace {

namespace fs = std::filesystem;
using namespace nl::host::adb;

std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

void parsesDevices() {
    const auto devices = parseDevices("* daemon not running; starting now at tcp:5037\r\n"
                                      "* daemon started successfully\r\n"
                                      "List of devices attached\r\n"
                                      "emulator-5554\tdevice\r\n"
                                      "ABCD1234\tunauthorized\r\n"
                                      "XYZ  device product:x model:Y transport_id:3\r\n"
                                      "\r\n");
    CHECK(devices.size() == 3);
    CHECK((devices[0] == Device{"emulator-5554", "device"}));
    CHECK((devices[1] == Device{"ABCD1234", "unauthorized"}));
    CHECK((devices[2] == Device{"XYZ", "device"})); // adb devices -l 的附加字段
    CHECK(parseDevices("List of devices attached\n\n").empty());
}

void detectsReverse() {
    CHECK(hasReverse("UsbFfs tcp:47100 tcp:47100\n", 47100));
    CHECK(hasReverse("emulator-5554 tcp:8080 tcp:8080\r\nemulator-5554 tcp:47100 tcp:47100\r\n", 47100));
    CHECK(!hasReverse("UsbFfs tcp:47100 tcp:47101\n", 47100));
    CHECK(!hasReverse("UsbFfs tcp:147100 tcp:47100\n", 47100)); // 只是后缀相同的端口不算
    CHECK(!hasReverse("", 47100));
}

void quotesForTheDeviceShell() {
    CHECK(shellQuote("netherlink://pair?v=1&ot=ab") == "'netherlink://pair?v=1&ot=ab'");
    CHECK(shellQuote("it's") == "'it'\\''s'");
}

void findsAdb() {
    const auto root = fs::temp_directory_path() / ("nl-adb-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
#ifdef _WIN32
    const std::string name = "adb.exe";
#else
    const std::string name = "adb";
#endif
    fs::create_directories(root / "sdk" / "platform-tools");
    fs::create_directories(root / "bin");
    std::ofstream(root / "sdk" / "platform-tools" / name) << "x";
    std::ofstream(root / "bin" / name) << "x";
#ifndef _WIN32
    CHECK(!isExecutable(root / "bin" / name));
    for (const auto& path : {root / "sdk" / "platform-tools" / name, root / "bin" / name}) {
        fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add);
    }
#endif

    std::map<std::string, std::string> vars;
    const auto env = [&](std::string_view key) -> std::optional<std::string> {
        const auto found = vars.find(std::string(key));
        return found == vars.end() ? std::nullopt : std::optional<std::string>(found->second);
    };
    CHECK(!findAdb(env));
#ifdef __APPLE__
    const auto macAdb = root / "Library/Android/sdk/platform-tools/adb";
    fs::create_directories(macAdb.parent_path());
    fs::copy_file(root / "bin" / name, macAdb);
    vars["HOME"] = utf8(root);
    CHECK(findAdb(env) == macAdb);
#endif
    vars["ANDROID_HOME"] = utf8(root / "sdk");
    CHECK(findAdb(env) == root / "sdk" / "platform-tools" / name);
    vars["PATH"] = utf8(root / "nothing") + (name == "adb" ? ":" : ";") + utf8(root / "bin");
    CHECK(findAdb(env) == root / "bin" / name); // PATH 优先于 SDK
    vars["NLK_ADB"] = utf8(root / "missing" / name);
    CHECK(!findAdb(env)); // 显式指定但不存在：不再猜
    vars["NLK_ADB"] = utf8(root / "sdk" / "platform-tools" / name);
    CHECK(findAdb(env) == root / "sdk" / "platform-tools" / name);

    std::error_code ignored;
    fs::remove_all(root, ignored);
}

void runsProcesses() {
#ifdef _WIN32
    const fs::path cmd = "C:\\Windows\\System32\\cmd.exe";
    auto echoed = run(cmd, {"/c", "echo hello && exit 3"}, std::chrono::seconds(10));
    CHECK(echoed.ok());
    if (echoed.ok()) {
        CHECK(echoed.value().output.find("hello") != std::string::npos);
        CHECK(echoed.value().exitCode == 3);
    }
    auto slow = run(cmd, {"/c", "ping -n 6 127.0.0.1 >nul"}, std::chrono::milliseconds(300));
    CHECK(!slow.ok() && slow.error().code == nl::ErrorCode::timeout);
    CHECK(!run("C:\\nope\\adb.exe", {"devices"}, std::chrono::seconds(2)).ok());
#else
    using namespace std::chrono_literals;
    const std::string arg = "a b'c&$HOME";
    auto echoed = run("/bin/sh", {"-c", "printf %s \"$1\"; printf err >&2; exit 3", "test", arg}, 3s);
    CHECK(echoed && echoed.value().exitCode == 3 && echoed.value().output == arg + "err");
    auto slow = run("/bin/sleep", {"6"}, 200ms);
    CHECK(!slow && slow.error().code == nl::ErrorCode::timeout);
    CHECK(!run("/no-such-nlk-path/adb", {"devices"}, 2s));
    // Do not wait for an inherited pipe when the original adb client has exited.
    const auto started = std::chrono::steady_clock::now();
    auto background = run("/bin/sh", {"-c", "sleep 3 & printf ready"}, 1s);
    CHECK(background && background.value().output == "ready");
    CHECK(std::chrono::steady_clock::now() - started < 2s);
#endif
}

} // namespace

int main() {
    parsesDevices();
    detectsReverse();
    quotesForTheDeviceShell();
    findsAdb();
    runsProcesses();
    return nl::test::finish("adb_tests");
}
