// Per-user install: one folder in %LOCALAPPDATA%, one Run entry, one entry in Settings > Apps.
#include "notch.h"

#include <shlobj.h>

namespace fs = std::filesystem;

namespace notch {
namespace {

constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kAppKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\SimpleNotchMusic";

void SetText(const wchar_t* key, const wchar_t* name, const std::wstring& value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, value.c_str(), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
}

void SetNumber(const wchar_t* key, const wchar_t* name, DWORD value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_DWORD, &value, sizeof value);
}

bool Start(std::wstring command, const wchar_t* folder) {
    STARTUPINFOW startup{sizeof startup};
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, folder, &startup, &info)) return false;
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
    return true;
}

void CloseRunningCopy() {
    const HWND window = FindWindowW(kWindowClass, nullptr);
    if (!window) return;
    DWORD process_id = 0;
    GetWindowThreadProcessId(window, &process_id);
    const winrt::handle process{OpenProcess(SYNCHRONIZE, FALSE, process_id)};
    PostMessageW(window, WM_CLOSE, 0, 0);
    if (process) WaitForSingleObject(process.get(), 10000);
}

}  // namespace

fs::path ExePath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

fs::path InstallFolder() {
    PWSTR local = nullptr;
    const HRESULT found = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local);
    const fs::path folder = SUCCEEDED(found) ? fs::path(local) / L"SimpleNotchMusic" : fs::path();
    CoTaskMemFree(local);
    if (folder.empty()) ExitProcess(1);  // never fall back to a relative folder: this one gets emptied and deleted
    return folder;
}

bool Install() {
    const fs::path self = ExePath(), folder = InstallFolder(), target = folder / L"SimpleNotchMusic.exe";
    std::error_code error;
    if (fs::equivalent(self, target, error)) return false;

    // The same file opened again only opens the running pill. CopyFile keeps the write time.
    const bool same = fs::exists(target, error) && fs::file_size(self, error) == fs::file_size(target, error) &&
                      fs::last_write_time(self, error) == fs::last_write_time(target, error);
    if (!same) {
        CloseRunningCopy();
        fs::create_directories(folder, error);
        if (!CopyFileW(self.c_str(), target.c_str(), FALSE)) {
            MessageBoxW(nullptr, L"SimpleNotchMusic could not copy itself into your user folder.", L"SimpleNotchMusic", MB_OK | MB_ICONERROR);
            return true;
        }
    }

    const std::wstring quoted = L"\"" + target.wstring() + L"\"";
    SetText(kRunKey, L"SimpleNotchMusic", quoted);
    SetText(kAppKey, L"DisplayName", L"SimpleNotchMusic");
    SetText(kAppKey, L"DisplayIcon", target.wstring());
    SetText(kAppKey, L"DisplayVersion", L"1.0.0");
    SetText(kAppKey, L"Publisher", L"Endokelp");
    SetText(kAppKey, L"InstallLocation", folder.wstring());
    SetText(kAppKey, L"UninstallString", quoted + L" --uninstall");
    SetNumber(kAppKey, L"NoModify", 1);
    SetNumber(kAppKey, L"NoRepair", 1);
    Start(quoted, folder.c_str());
    return true;
}

void Uninstall() {
    CloseRunningCopy();
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"SimpleNotchMusic");
    RegDeleteTreeW(HKEY_CURRENT_USER, kAppKey);

    // Only what the app put there: a file of the user's stays, and so does the folder around it.
    const fs::path self = ExePath(), folder = InstallFolder(), target = folder / L"SimpleNotchMusic.exe";
    std::error_code error;
    for (const wchar_t* own : {L"cache", L"yt-dlp.exe", L"yt-dlp.exe.part", L"yt-dlp.exe.old", L"yt-dlp.exe.new"})
        fs::remove_all(folder / own, error);
    if (!fs::equivalent(self, target, error)) {
        fs::remove(target, error);
        fs::remove(folder, error);
        return;
    }
    // A running exe cannot delete itself, so cmd removes it and the then-empty folder once this process has gone.
    // rmdir without /s cannot recurse.
    wchar_t system[MAX_PATH]{};
    GetSystemDirectoryW(system, MAX_PATH);
    Start(L"\"" + std::wstring(system) + L"\\cmd.exe\" /d /s /c \"ping -n 3 127.0.0.1 >nul & del /f /q \"" + self.wstring() +
              L"\" & rmdir \"" + folder.wstring() + L"\"\"",
          system);
}

}  // namespace notch
