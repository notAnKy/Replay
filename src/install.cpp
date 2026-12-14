#include "install.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace {

constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Replay";
constexpr wchar_t kVersion[] = L"1.1.0";

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    return s;
}

std::wstring InstallDir() { return KnownFolder(FOLDERID_UserProgramFiles) + L"\\Replay"; }  // %LOCALAPPDATA%\Programs
std::wstring InstalledExe() { return InstallDir() + L"\\Replay.exe"; }
std::wstring StartMenuLink() { return KnownFolder(FOLDERID_Programs) + L"\\Replay.lnk"; }
std::wstring DesktopLink() { return KnownFolder(FOLDERID_Desktop) + L"\\Replay.lnk"; }

std::wstring SelfPath() {
    wchar_t buf[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf));
    return buf;
}

bool SamePath(const std::wstring& a, const std::wstring& b) {
    wchar_t fa[MAX_PATH * 2], fb[MAX_PATH * 2];
    if (!GetFullPathNameW(a.c_str(), (DWORD)std::size(fa), fa, nullptr)) return false;
    if (!GetFullPathNameW(b.c_str(), (DWORD)std::size(fb), fb, nullptr)) return false;
    return _wcsicmp(fa, fb) == 0;
}

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

HRESULT MakeShortcut(const std::wstring& link, const std::wstring& target) {
    ComPtr<IShellLinkW> sl;
    HR_CHECK(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)));
    sl->SetPath(target.c_str());
    sl->SetWorkingDirectory(InstallDir().c_str());
    sl->SetDescription(L"Replay - save the last seconds of gameplay");
    sl->SetIconLocation(target.c_str(), 0);
    ComPtr<IPersistFile> pf;
    HR_CHECK(sl.As(&pf));
    return pf->Save(link.c_str(), TRUE);
}

void SetRegStr(HKEY k, const wchar_t* name, const std::wstring& v) {
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}

void SetRegDword(HKEY k, const wchar_t* name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v)); }

// Ask a running Replay (the installed one) to quit, and wait for it.
void CloseRunningReplay() {
    HWND h = FindWindowW(L"ReplayMainWindow", L"Replay");
    if (!h) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);  // our own app only, just to wait for it to exit
    PostMessageW(h, WM_COMMAND, 1005 /* ID_EXIT */, 0);
    if (proc) {
        WaitForSingleObject(proc, 8000);
        CloseHandle(proc);
    } else {
        Sleep(3000);
    }
}

bool Install() {
    const std::wstring dir = InstallDir(), exe = InstalledExe();
    CloseRunningReplay();
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (!CopyFileW(SelfPath().c_str(), exe.c_str(), FALSE)) {
        wchar_t b[200];
        swprintf_s(b, L"Couldn't copy Replay to %s (error %lu).", dir.c_str(), GetLastError());
        MessageBoxW(nullptr, b, L"Replay", MB_ICONWARNING);
        return false;
    }
    MakeShortcut(StartMenuLink(), exe);
    MakeShortcut(DesktopLink(), exe);

    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        SetRegStr(k, L"DisplayName", L"Replay");
        SetRegStr(k, L"DisplayVersion", kVersion);
        SetRegStr(k, L"Publisher", L"Replay");
        SetRegStr(k, L"DisplayIcon", exe);
        SetRegStr(k, L"InstallLocation", dir);
        SetRegStr(k, L"UninstallString", L"\"" + exe + L"\" --uninstall");
        SetRegDword(k, L"NoModify", 1);
        SetRegDword(k, L"NoRepair", 1);
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExW(exe.c_str(), GetFileExInfoStandard, &fa)) SetRegDword(k, L"EstimatedSize", fa.nFileSizeLow / 1024);
        RegCloseKey(k);
    }
    Log(L"Installed to %s", exe.c_str());
    ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
    return true;
}

void Uninstall() {
    if (MessageBoxW(nullptr,
                    L"Uninstall Replay?\n\nYour saved clips are NOT deleted (they stay in your clips folder).",
                    L"Uninstall Replay", MB_YESNO | MB_ICONQUESTION) != IDYES)
        return;
    CloseRunningReplay();
    DeleteFileW(StartMenuLink().c_str());
    DeleteFileW(DesktopLink().c_str());
    HKEY run;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &run) ==
        ERROR_SUCCESS) {
        RegDeleteValueW(run, L"Replay");
        RegCloseKey(run);
    }
    RegDeleteKeyW(HKEY_CURRENT_USER, kUninstallKey);
    // We can't delete our own running .exe, so a hidden cmd removes the folder a moment after we exit.
    std::wstring cmd = L"/c ping 127.0.0.1 -n 3 >nul & rmdir /s /q \"" + InstallDir() + L"\"";
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    ShellExecuteW(nullptr, L"open", (std::wstring(sys) + L"\\cmd.exe").c_str(), cmd.c_str(), nullptr, SW_HIDE);
    MessageBoxW(nullptr, L"Replay was uninstalled.", L"Replay", MB_ICONINFORMATION);
}

}  // namespace

bool HandleInstall(const wchar_t* cmdLine, bool firstRun) {
    const std::wstring args = cmdLine ? cmdLine : L"";
    if (args.find(L"--uninstall") != std::wstring::npos) {
        Uninstall();
        return true;
    }
    if (args.find(L"--tray") != std::wstring::npos) return false;  // started with Windows: never ask anything
    if (args.find(L"--no-install") != std::wstring::npos) return false;

    const std::wstring self = SelfPath();
    if (SamePath(self, InstalledExe())) return false;  // we ARE the installed copy

    const bool installedExists = Exists(InstalledExe());
    if (args.find(L"--install") == std::wstring::npos) {
        if (!firstRun && !installedExists) return false;  // user chose "just run it" before: don't nag
        const wchar_t* text = installedExists
            ? L"Replay is already installed on this PC.\n\nUpdate the installed Replay with this version?\n"
              L"(Your settings and clips are kept.)"
            : L"Install Replay on this PC?\n\n"
              L"Yes: installs it for your user (no admin needed), adds it to the Start menu and desktop, "
              L"and lists it in Settings > Apps so you can uninstall it any time.\n\n"
              L"No: just run it from here.";
        if (MessageBoxW(nullptr, text, L"Replay", MB_YESNO | MB_ICONQUESTION) != IDYES) return false;
    }
    return Install();
}
