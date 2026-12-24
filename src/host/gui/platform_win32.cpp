#include "platform_win32.hpp"
#include <RmlUi_Platform_Win32.h>
#include <shobjidl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <stdexcept>

namespace nl::gui {
    using Microsoft::WRL::ComPtr;

    bool Win32Platform::systemDark() {
        DWORD light = 1, size = sizeof(light);
        RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &light,
            &size
        );
        return !light;
    }
    bool Win32Platform::animations() {
        BOOL animate = FALSE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
        return animate != FALSE;
    }
    void Win32Platform::frameDark(bool dark) {
        const BOOL value = dark;
        DwmSetWindowAttribute(window_, 20, &value, sizeof(value));
    }
    bool Win32Platform::confirm(const std::string& question) {
        return MessageBoxW(
                   window_,
                   RmlWin32::ConvertToUTF16(question).c_str(),
                   L"NetherLink",
                   MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2
               )
            == IDYES;
    }
    std::vector<std::filesystem::path> Win32Platform::pick(bool folders) {
        ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
            throw std::runtime_error("无法打开文件选择器");
        DWORD flags = FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR;
        if (folders) flags |= FOS_PICKFOLDERS | FOS_ALLOWMULTISELECT;
        else {
            flags |= FOS_FILEMUSTEXIST;
            COMDLG_FILTERSPEC spec{L"MCDevTool (*.json)", L"*.json"};
            dlg->SetFileTypes(1, &spec);
        }
        dlg->SetOptions(flags);
        if (FAILED(dlg->Show(window_))) return {};
        ComPtr<IShellItemArray> items;
        if (FAILED(dlg->GetResults(&items))) return {};
        DWORD count = 0;
        items->GetCount(&count);
        std::vector<std::filesystem::path> result;
        for (DWORD i = 0; i < count; ++i) {
            ComPtr<IShellItem> item;
            PWSTR              file = nullptr;
            if (SUCCEEDED(items->GetItemAt(i, &item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &file))) {
                result.emplace_back(file);
                CoTaskMemFree(file);
            }
        }
        return result;
    }
    void Win32Platform::openUrl(const std::string& url) {
        ShellExecuteW(window_, L"open", RmlWin32::ConvertToUTF16(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    void Win32Platform::reveal(const std::filesystem::path& file) {
        auto native = file;
        native.make_preferred();
        if (auto* item = ILCreateFromPathW(native.c_str())) {
            SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
            ILFree(item);
        }
    }
    void Win32Platform::minimize() { ShowWindow(window_, SW_MINIMIZE); }
    void Win32Platform::toggleMaximize() { ShowWindow(window_, IsZoomed(window_) ? SW_RESTORE : SW_MAXIMIZE); }
    void Win32Platform::close() { PostMessageW(window_, WM_CLOSE, 0, 0); }
    bool Win32Platform::maximized() { return IsZoomed(window_) != FALSE; }
    void Win32Platform::startTimer(Timer timer, int milliseconds) {
        SetTimer(window_, static_cast<UINT_PTR>(timer), static_cast<UINT>(milliseconds), nullptr);
    }
    void Win32Platform::stopTimer(Timer timer) { KillTimer(window_, static_cast<UINT_PTR>(timer)); }
    void Win32Platform::capturePointer(bool capture) {
        if (capture) SetCapture(window_);
        else ReleaseCapture();
    }
    std::function<void()> Win32Platform::waker() {
        return [window = window_] { PostMessageW(window, messageData, 0, 0); };
    }

} // namespace nl::gui
