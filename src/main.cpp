// Replay - a tiny instant-replay clipper for Windows.
//
// Anti-cheat safety: this program never opens, reads, writes or injects into
// any other process (no OpenProcess, no DLL injection, no DirectX hooks, no
// keyboard hooks). It uses only the same public Windows APIs as OBS / Discord /
// Xbox Game Bar: Windows.Graphics.Capture for the screen, WASAPI loopback for
// sound and RegisterHotKey for the save key.

#include "common.h"
#include "recorder.h"
#include "gamename.h"
#include "install.h"
#include "popup.h"
#include "settings.h"

#include <commctrl.h>
#include <mfapi.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

constexpr UINT kTrayId = 1;
constexpr int kHotkeyId = 1;
constexpr int kLongHotkeyId = 2;
constexpr UINT_PTR kRestartTimer = 1;
enum { ID_SAVE = 1001, ID_SETTINGS, ID_OPEN_FOLDER, ID_TOGGLE, ID_EXIT };

HWND g_hwnd = nullptr;
Settings g_settings;
Recorder g_rec;
HICON g_iconOn = nullptr, g_iconOff = nullptr, g_iconBig = nullptr;
UINT g_taskbarCreated = 0;
bool g_paused = false;
bool g_hotkeyOk = false;
bool g_hotkeyEditing = false;
int g_lastSaveSeconds = 20;
std::wstring g_lastSaveName;

// Draws the tray icon (a dot with a white ring) so we need no image files.
HICON MakeDotIcon(int size, BYTE r, BYTE g, BYTE b) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color) return LoadIconW(nullptr, IDI_APPLICATION);

    auto* px = static_cast<uint32_t*>(bits);
    const float c = (size - 1) / 2.f, rad = size * 0.46f, ring = std::max(1.f, size * 0.09f);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            float d = std::hypot(x - c, y - c);
            float outer = std::clamp(rad + 0.5f - d, 0.f, 1.f);
            float inner = std::clamp(rad - ring + 0.5f - d, 0.f, 1.f);
            float white = outer - inner;
            BYTE A = (BYTE)(outer * 255);
            BYTE R = (BYTE)(r * inner + 255 * white);
            BYTE G = (BYTE)(g * inner + 255 * white);
            BYTE B = (BYTE)(b * inner + 255 * white);
            px[y * size + x] = (uint32_t)A << 24 | (uint32_t)R << 16 | (uint32_t)G << 8 | B;  // premultiplied
        }
    }
    std::vector<BYTE> maskBits((size_t)((size + 15) / 16) * 2 * size, 0);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, maskBits.data());
    ICONINFO ii{TRUE, 0, 0, mask, color};
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

std::wstring TipText() {
    std::wstring tip = L"Replay - ";
    if (g_paused)
        tip += L"paused";
    else if (g_rec.Running())
        tip += L"recording " + g_rec.Description();
    else
        tip += L"not recording (error)";
    tip += L"\nSave clip: " + HotkeyToString(g_settings.hotkeyMods, g_settings.hotkeyVk);
    return tip.substr(0, 127);
}

void TrayUpdate(DWORD what = NIM_MODIFY) {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_hwnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = (g_rec.Running() && !g_paused) ? g_iconOn : g_iconOff;
    wcsncpy_s(nid.szTip, TipText().c_str(), _TRUNCATE);
    Shell_NotifyIconW(what, &nid);
    if (what == NIM_ADD) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }

    // Same status in the main window.
    const bool rec = g_rec.Running() && !g_paused;
    std::wstring status;
    if (g_paused)
        status = L"●  Paused (right-click the tray icon to resume)";
    else if (rec)
        status = L"●  Recording " + g_rec.Description() + L"  •  " +
                 HotkeyToString(g_settings.hotkeyMods, g_settings.hotkeyVk) + L" saves a clip";
    else
        status = L"●  Not recording (an error happened, see the tray message)";
    SetSettingsWindowStatus(status, rec);
}

void TrayRemove() {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_hwnd;
    nid.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

void Notify(const std::wstring& title, const std::wstring& text, bool warning = false) {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_hwnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = (warning ? NIIF_WARNING : NIIF_INFO) | NIIF_NOSOUND;
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void UnregisterAppHotkeys() {
    UnregisterHotKey(g_hwnd, kHotkeyId);
    UnregisterHotKey(g_hwnd, kLongHotkeyId);
}

void RegisterAppHotkey() {
    UnregisterAppHotkeys();
    std::wstring taken;
    g_hotkeyOk = RegisterHotKey(g_hwnd, kHotkeyId, g_settings.hotkeyMods | MOD_NOREPEAT, g_settings.hotkeyVk) != FALSE;
    if (!g_hotkeyOk) taken = HotkeyToString(g_settings.hotkeyMods, g_settings.hotkeyVk);
    if (g_settings.longClipEnabled &&
        !RegisterHotKey(g_hwnd, kLongHotkeyId, g_settings.longHotkeyMods | MOD_NOREPEAT, g_settings.longHotkeyVk)) {
        if (!taken.empty()) taken += L" and ";
        taken += HotkeyToString(g_settings.longHotkeyMods, g_settings.longHotkeyVk);
    }
    if (!taken.empty()) {
        Log(L"RegisterHotKey failed for %s: %lu", taken.c_str(), GetLastError());
        Notify(L"Hotkey is taken",
               taken + L" is already used by another app (for example the NVIDIA overlay). Pick another one in Replay.",
               true);
    }
}

void SaveClipNow(int seconds) {
    g_lastSaveSeconds = seconds;
    g_lastSaveName = g_settings.nameAfterGame ? DetectGameName() : L"";
    g_rec.SaveClip(g_hwnd, seconds, g_lastSaveName);
}

void StartRecording() {
    std::wstring err;
    PopupSetMonitor(FindMonitor(g_settings.monitor));
    if (!g_rec.Start(g_settings, g_hwnd, err)) {
        Notify(L"Replay couldn't start recording", err, true);
    } else {
        // Tell the user once if their chosen video format isn't possible on this GPU.
        static std::wstring lastNote;
        const std::wstring note = g_rec.CodecNote();
        if (!note.empty() && note != lastNote) Notify(L"Video format changed", note, true);
        lastNote = note;
    }
    TrayUpdate();
}

void OpenFolder() {
    SHCreateDirectoryExW(nullptr, g_settings.saveFolder.c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", g_settings.saveFolder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void OpenSettings() {
    ShowSettingsWindow(g_hwnd, g_settings, ListGpus());
    TrayUpdate();
}

void ShowMenu(int x, int y) {
    HMENU m = CreatePopupMenu();
    std::wstring saveText = L"Save clip now\t" + HotkeyToString(g_settings.hotkeyMods, g_settings.hotkeyVk);
    AppendMenuW(m, MF_STRING, ID_SETTINGS, L"Open Replay");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_rec.Running() ? 0 : MF_GRAYED), ID_SAVE, saveText.c_str());
    AppendMenuW(m, MF_STRING, ID_OPEN_FOLDER, L"Open clips folder");
    AppendMenuW(m, MF_STRING, ID_TOGGLE, g_paused ? L"Resume recording" : L"Pause recording");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Quit Replay");
    SetMenuDefaultItem(m, ID_SETTINGS, FALSE);
    SetForegroundWindow(g_hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, 0, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_HOTKEY:
            if (wp == kHotkeyId) SaveClipNow(g_settings.clipSeconds);
            if (wp == kLongHotkeyId && g_settings.longClipEnabled) SaveClipNow(g_settings.longClipSeconds);
            return 0;

        case WM_APP_TRAY:
            switch (LOWORD(lp)) {
                case NIN_SELECT:
                case NIN_KEYSELECT: OpenSettings(); break;
                case WM_CONTEXTMENU: ShowMenu(GET_X_LPARAM(wp), GET_Y_LPARAM(wp)); break;
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_SAVE: SaveClipNow(g_settings.clipSeconds); break;
                case ID_SETTINGS: OpenSettings(); break;
                case ID_OPEN_FOLDER: OpenFolder(); break;
                case ID_TOGGLE:
                    g_paused = !g_paused;
                    if (g_paused) g_rec.Stop(); else StartRecording();
                    TrayUpdate();
                    break;
                case ID_EXIT: DestroyWindow(hwnd); break;
            }
            return 0;

        case WM_APP_CLIP_SAVED: {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp));
            if (wp) {
                if (g_settings.playSound) PlaySoundW((LPCWSTR)SND_ALIAS_SYSTEMASTERISK, nullptr, SND_ALIAS_ID | SND_ASYNC);
                PopupShow(L"Clip saved", (g_lastSaveName.empty() ? L"" : g_lastSaveName + L" · ") + L"last " +
                                             std::to_wstring(g_lastSaveSeconds) + L"s");
                RefreshClipsList();
            } else {
                if (g_settings.playSound) PlaySoundW((LPCWSTR)SND_ALIAS_SYSTEMHAND, nullptr, SND_ALIAS_ID | SND_ASYNC);
                PopupShow(L"Couldn't save clip", *text, true, 3000);
            }
            return 0;
        }

        case WM_APP_APPLY_SETTINGS: {
            std::unique_ptr<Settings> s(reinterpret_cast<Settings*>(lp));
            const bool restart = RecordingSettingsDiffer(g_settings, *s);
            const bool startupChanged = s->startWithWindows != g_settings.startWithWindows;
            g_settings = *s;
            SaveSettings(g_settings);
            if (startupChanged) SetStartWithWindows(g_settings.startWithWindows);
            if (restart && !g_paused) StartRecording();
            if (!g_hotkeyEditing) RegisterAppHotkey();
            TrayUpdate();
            PopupShow(L"Settings applied", L"");
            return 0;
        }

        case WM_APP_HOTKEY_EDITING:
            g_hotkeyEditing = wp != 0;
            if (g_hotkeyEditing)
                UnregisterAppHotkeys();  // let the box capture the key combo
            else
                RegisterAppHotkey();
            return 0;

        case WM_APP_SETTINGS_CLOSED:  // window closed: app keeps running in the tray
            if (g_hotkeyEditing) {
                g_hotkeyEditing = false;
                RegisterAppHotkey();
            }
            return 0;

        case WM_APP_OPEN_FOLDER:
            OpenFolder();
            return 0;

        case WM_APP_RESTART:
            if (!g_paused) {
                Log(L"Restarting recorder after an error");
                StartRecording();
            }
            return 0;

        case WM_DISPLAYCHANGE:  // resolution / monitor changed
            SetTimer(hwnd, kRestartTimer, 2000, nullptr);
            return 0;

        case WM_POWERBROADCAST:
            if (wp == PBT_APMSUSPEND) g_rec.Stop();
            if (wp == PBT_APMRESUMEAUTOMATIC) SetTimer(hwnd, kRestartTimer, 3000, nullptr);
            return TRUE;

        case WM_TIMER:
            if (wp == kRestartTimer) {
                KillTimer(hwnd, kRestartTimer);
                if (!g_paused) StartRecording();
            }
            return 0;

        case WM_DESTROY:
            g_rec.WaitForSave(5000);
            g_rec.Stop();
            UnregisterAppHotkeys();
            TrayRemove();
            PostQuitMessage(0);
            return 0;
    }
    if (msg == g_taskbarCreated && g_taskbarCreated) {  // Explorer restarted
        TrayUpdate(NIM_ADD);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // "--tray" = started with Windows: stay hidden in the tray instead of opening the window.
    const bool startInTray = cmdLine && wcsstr(cmdLine, L"--tray") != nullptr;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool firstRun = !SettingsFileExists();
    // First run from e.g. Downloads: offer to install (Start menu, desktop, Settings > Apps). Also handles
    // updating an installed copy and "--uninstall" from Settings > Apps.
    if (HandleInstall(cmdLine, firstRun)) {
        CoUninitialize();
        return 0;
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\ReplayClipper.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // Already running in the background: just bring its window up.
        HWND existing = FindWindowW(L"ReplayMainWindow", L"Replay");
        if (existing) {
            AllowSetForegroundWindow(ASFW_ANY);
            PostMessageW(existing, WM_COMMAND, ID_SETTINGS, 0);
        }
        return 0;
    }

    // Be a polite background app so the game always comes first:
    //  - "Efficiency mode" (EcoQoS): on Intel 12th-14th gen, Windows runs us on the small E-cores and
    //    leaves the big P-cores to the game.
    //  - Below-normal priority: if the CPU is ever busy, game threads always run before ours.
    // Our real work (capture, scale, encode) runs on the GPU's separate video engine anyway.
    PROCESS_POWER_THROTTLING_STATE pt{};
    pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    pt.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof(pt));
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

    MFStartup(MF_VERSION);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_HOTKEY_CLASS | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);

    LogInit(AppDataDir() + L"\\replay.log");
    Log(L"Replay starting");
    g_settings = LoadSettings();
    if (firstRun) SaveSettings(g_settings);

    const int smallIcon = GetSystemMetrics(SM_CXSMICON);
    g_iconOn = MakeDotIcon(smallIcon, 230, 40, 50);
    g_iconOff = MakeDotIcon(smallIcon, 130, 130, 130);
    // App icon (title bar, taskbar, Alt+Tab) comes from res\replay.ico. The tray keeps the simple
    // red/gray dot so you can see at a glance whether it's recording.
    g_iconBig = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                  GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    HICON appSmall = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, smallIcon, smallIcon, LR_DEFAULTCOLOR);
    if (!g_iconBig) g_iconBig = MakeDotIcon(GetSystemMetrics(SM_CXICON), 230, 40, 50);
    if (!appSmall) appSmall = g_iconOn;
    PopupInit(MakeDotIcon(64, 230, 40, 50));

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = MainProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"ReplayMainWindow";
    wc.hIcon = g_iconBig;
    wc.hIconSm = appSmall;
    RegisterClassExW(&wc);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Replay", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_iconBig);
    SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)appSmall);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    StartRecording();
    TrayUpdate(NIM_ADD);
    RegisterAppHotkey();
    if (startInTray) {
        if (g_rec.Running())
            PopupShow(L"Replay is recording",
                      HotkeyToString(g_settings.hotkeyMods, g_settings.hotkeyVk) + L" saves a clip", false, 2500);
    } else {
        OpenSettings();
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        HWND sw = GetSettingsWindow();
        if (sw && IsDialogMessageW(sw, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    MFShutdown();
    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return 0;
}
