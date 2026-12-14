#include "settings.h"

#include <shlobj.h>

#include <algorithm>

namespace {

std::wstring IniPath() { return AppDataDir() + L"\\settings.ini"; }

int ReadInt(const wchar_t* key, int def) {
    return (int)GetPrivateProfileIntW(L"Replay", key, def, IniPath().c_str());
}

std::wstring ReadStr(const wchar_t* key, const std::wstring& def) {
    wchar_t buf[1024];
    GetPrivateProfileStringW(L"Replay", key, def.c_str(), buf, 1024, IniPath().c_str());
    return buf;
}

void WriteInt(const wchar_t* key, int v) {
    WritePrivateProfileStringW(L"Replay", key, std::to_wstring(v).c_str(), IniPath().c_str());
}

void WriteStr(const wchar_t* key, const std::wstring& v) {
    WritePrivateProfileStringW(L"Replay", key, v.c_str(), IniPath().c_str());
}

}  // namespace

std::wstring DefaultSaveFolder() {
    std::wstring dir;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &p))) {
        dir = p;
        CoTaskMemFree(p);
    } else if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &p))) {
        dir = p;
        CoTaskMemFree(p);
    }
    return dir + L"\\Replay";
}

bool SettingsFileExists() { return GetFileAttributesW(IniPath().c_str()) != INVALID_FILE_ATTRIBUTES; }

Settings LoadSettings() {
    Settings s;
    s.clipSeconds = std::clamp(ReadInt(L"ClipSeconds", s.clipSeconds), 5, 300);
    s.outputHeight = std::clamp(ReadInt(L"OutputHeight", s.outputHeight), 0, 4320);
    s.fps = ReadInt(L"Fps", s.fps) == 30 ? 30 : 60;
    s.bitrateMbps = std::clamp(ReadInt(L"BitrateMbps", s.bitrateMbps), 2, 150);
    s.gpuName = ReadStr(L"Gpu", L"");
    s.codec = (Codec)std::clamp(ReadInt(L"Codec", 0), 0, 2);
    s.recordAudio = ReadInt(L"RecordAudio", s.recordAudio) != 0;
    s.recordMic = ReadInt(L"RecordMic", s.recordMic) != 0;
    s.captureCursor = ReadInt(L"CaptureCursor", s.captureCursor) != 0;
    s.nameAfterGame = ReadInt(L"NameAfterGame", s.nameAfterGame) != 0;
    s.playSound = ReadInt(L"PlaySound", s.playSound) != 0;
    s.startWithWindows = ReadInt(L"StartWithWindows", s.startWithWindows) != 0;
    s.hotkeyMods = (UINT)ReadInt(L"HotkeyMods", (int)s.hotkeyMods) & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN);
    s.hotkeyVk = (UINT)ReadInt(L"HotkeyVk", (int)s.hotkeyVk);
    if (s.hotkeyVk == 0 || s.hotkeyVk > 0xFE) s.hotkeyVk = VK_F10;
    s.monitor = ReadStr(L"Monitor", L"");
    s.longClipEnabled = ReadInt(L"LongClipEnabled", s.longClipEnabled) != 0;
    s.longClipSeconds = std::clamp(ReadInt(L"LongClipSeconds", s.longClipSeconds), 10, 600);
    s.longHotkeyMods = (UINT)ReadInt(L"LongHotkeyMods", (int)s.longHotkeyMods) & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN);
    s.longHotkeyVk = (UINT)ReadInt(L"LongHotkeyVk", (int)s.longHotkeyVk);
    if (s.longHotkeyVk == 0 || s.longHotkeyVk > 0xFE) s.longHotkeyVk = VK_F9;
    s.saveFolder = ReadStr(L"SaveFolder", L"");
    if (s.saveFolder.empty()) s.saveFolder = DefaultSaveFolder();
    return s;
}

void SaveSettings(const Settings& s) {
    WriteInt(L"ClipSeconds", s.clipSeconds);
    WriteInt(L"OutputHeight", s.outputHeight);
    WriteInt(L"Fps", s.fps);
    WriteInt(L"BitrateMbps", s.bitrateMbps);
    WriteStr(L"Gpu", s.gpuName);
    WriteInt(L"Codec", (int)s.codec);
    WriteInt(L"RecordAudio", s.recordAudio);
    WriteInt(L"RecordMic", s.recordMic);
    WriteInt(L"CaptureCursor", s.captureCursor);
    WriteInt(L"NameAfterGame", s.nameAfterGame);
    WriteInt(L"PlaySound", s.playSound);
    WriteInt(L"StartWithWindows", s.startWithWindows);
    WriteInt(L"HotkeyMods", (int)s.hotkeyMods);
    WriteInt(L"HotkeyVk", (int)s.hotkeyVk);
    WriteStr(L"Monitor", s.monitor);
    WriteInt(L"LongClipEnabled", s.longClipEnabled);
    WriteInt(L"LongClipSeconds", s.longClipSeconds);
    WriteInt(L"LongHotkeyMods", (int)s.longHotkeyMods);
    WriteInt(L"LongHotkeyVk", (int)s.longHotkeyVk);
    WriteStr(L"SaveFolder", s.saveFolder);
}

bool RecordingSettingsDiffer(const Settings& a, const Settings& b) {
    return a.clipSeconds != b.clipSeconds || a.outputHeight != b.outputHeight || a.fps != b.fps ||
           a.bitrateMbps != b.bitrateMbps || a.codec != b.codec || a.gpuName != b.gpuName || a.recordAudio != b.recordAudio ||
           a.recordMic != b.recordMic ||
           a.captureCursor != b.captureCursor || a.monitor != b.monitor || a.BufferSeconds() != b.BufferSeconds();
}

std::vector<MonitorEntry> ListMonitors() {
    std::vector<MonitorEntry> out;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* list = reinterpret_cast<std::vector<MonitorEntry>*>(lp);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(mon, &mi)) return TRUE;
            MonitorEntry e;
            e.device = mi.szDevice;
            e.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            e.handle = mon;
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
                e.width = (int)dm.dmPelsWidth;
                e.height = (int)dm.dmPelsHeight;
            } else {
                e.width = mi.rcMonitor.right - mi.rcMonitor.left;
                e.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
            }
            // "\\.\DISPLAY2" -> 2
            size_t p = e.device.find_last_not_of(L"0123456789");
            e.number = (p != std::wstring::npos && p + 1 < e.device.size()) ? _wtoi(e.device.c_str() + p + 1) : 0;
            list->push_back(e);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&out));
    std::sort(out.begin(), out.end(), [](const MonitorEntry& a, const MonitorEntry& b) { return a.number < b.number; });
    return out;
}

HMONITOR FindMonitor(const std::wstring& device) {
    if (!device.empty())
        for (auto& m : ListMonitors())
            if (_wcsicmp(m.device.c_str(), device.c_str()) == 0) return m.handle;
    return MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

std::wstring HotkeyToString(UINT mods, UINT vk) {
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl+";
    if (mods & MOD_ALT) s += L"Alt+";
    if (mods & MOD_SHIFT) s += L"Shift+";
    if (mods & MOD_WIN) s += L"Win+";
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    bool ext = false;
    switch (vk) {
        case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_DIVIDE: case VK_NUMLOCK:
            ext = true;
            break;
    }
    wchar_t name[64] = {};
    LONG lp = (LONG)((sc & 0xFF) << 16) | (ext ? (1 << 24) : 0);
    if (GetKeyNameTextW(lp, name, 64) > 0)
        s += name;
    else
        s += L"Key " + std::to_wstring(vk);
    return s;
}

bool SetStartWithWindows(bool enable) {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE,
                      &key) != ERROR_SUCCESS)
        return false;
    LONG r;
    if (enable) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --tray";
        r = RegSetValueExW(key, L"Replay", 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(key, L"Replay");
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}
