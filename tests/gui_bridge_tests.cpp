#include "bridge.hpp"
#include "single_instance.hpp"
#include "platform_win32.hpp"
#include "daemon_harness.hpp"
#include "test_support.hpp"
#include <chrono>
#include <optional>
#include <string>

namespace {
    using namespace nl::gui;
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;

    template <class Poll>
    auto delivery(HWND window, Poll poll) {
        const auto deadline = Clock::now() + 4s;
        while (Clock::now() < deadline) {
            MSG message{};
            while (PeekMessageW(&message, window, messageData, messageData, PM_REMOVE)) {}
            auto data = poll();
            if (data) return data;
            MsgWaitForMultipleObjectsEx(0, nullptr, 100, QS_POSTMESSAGE, MWMO_INPUTAVAILABLE);
        }
        return decltype(poll()){};
    }
    void oneWorkbench() {
        const auto home  = std::filesystem::temp_directory_path() / "nlk-single-instance";
        auto       first = std::make_optional<InstanceLock>(home);
        CHECK(first->held());
        {
            InstanceLock second(home / "."); // the same directory, spelled differently
            CHECK(!second.held());
            InstanceLock other(home / "other");
            CHECK(other.held());
        }
        auto window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
        first->claim(window);
        CHECK(InstanceLock(home).reveal()); // a later start finds the window to bring up
        DestroyWindow(window);
        first.reset();
        CHECK(InstanceLock(home).held());
    }
    void observe(HWND hwnd, const std::wstring& cli) {
        nl::test::DaemonFixture daemon(NETHERLINK_VERSION);
        SetEnvironmentVariableW(L"NLK_HOME", daemon.home.c_str());
        SetEnvironmentVariableW(L"NLK_ACTOR", L"test-runner");
        Bridge bridge([hwnd] { PostMessageW(hwnd, messageData, 0, 0); }, daemon.home);
        auto   next    = [&] { return delivery(hwnd, [&] { return bridge.snapshot(); }); };
        auto   initial = next();
        CHECK(initial && initial->at("devices").size() == 1);
        CHECK(bridge.submit({"devices"}, ""));
        CHECK(!bridge.submit({"devices"}, ""));
        auto reply = delivery(hwnd, [&] { return bridge.result(); });
        CHECK(reply && reply->code == 0 && reply->payload["data"]["devices"].size() == 1);

        // A separate CLI process, not a child of the GUI. Its code and full output
        // must never become part of the activity feed.
        auto                command = L"\"" + cli + L"\" exec -c confidential_script --json";
        PROCESS_INFORMATION pi{};
        STARTUPINFOW        si{};
        si.cb = sizeof(si);
        if (!CreateProcessW(
                cli.c_str(),
                command.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_NO_WINDOW,
                nullptr,
                nullptr,
                &si,
                &pi
            )) {
            CHECK(false);
            return;
        }
        CHECK(WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0);
        DWORD exit = 0;
        GetExitCodeProcess(pi.hProcess, &exit);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CHECK(exit == 3);
        Json events = Json::array();
        for (int i = 0; i < 2 && events.size() < 2; ++i) {
            auto snap = next();
            if (!snap) break;
            for (auto& e : snap->at("events")) events.push_back(e);
        }
        CHECK(events.size() == 2);
        if (events.size() == 2) {
            CHECK(events[0]["command"] == "exec" && events[0]["actor"] == "test-runner");
            CHECK(events[0]["id"] == events[1]["id"] && events[1]["exit"] == 3);
            CHECK(events.dump().find("confidential_script") == std::string::npos);
        }
    }
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    auto hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    CHECK(hwnd != nullptr);
    if (hwnd) observe(hwnd, argv[1]);
    oneWorkbench();
    DestroyWindow(hwnd);
    return nl::test::finish("gui_bridge");
}
