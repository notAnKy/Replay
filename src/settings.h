#pragma once
#include "common.h"

#include <algorithm>

struct Settings {
    int clipSeconds = 20;
    int outputHeight = 0;    // 0 = native screen resolution
    int fps = 60;            // 30 or 60
    int bitrateMbps = 20;    // H.264 bitrate for the chosen quality; HEVC/AV1 use less (see CodecBitrateFactor)
    Codec codec = Codec::H264;
    std::wstring gpuName;    // empty = automatic (fastest GPU)
    std::wstring monitor;    // display device name like \\.\DISPLAY2; empty = main monitor
    bool recordAudio = true;
    bool recordMic = false;  // your voice; off by default
    bool captureCursor = false;
    bool nameAfterGame = true;  // "Fortnite_2026-..." instead of "Replay_2026-..."
    bool playSound = false;
    bool startWithWindows = false;
    UINT hotkeyMods = MOD_ALT;
    UINT hotkeyVk = VK_F10;
    // Optional second hotkey that saves a longer clip (costs only RAM, off by default).
    bool longClipEnabled = false;
    int longClipSeconds = 60;
    UINT longHotkeyMods = MOD_ALT;
    UINT longHotkeyVk = VK_F9;
    std::wstring saveFolder;

    // How many seconds the replay buffer must hold.
    int BufferSeconds() const { return longClipEnabled ? std::max(clipSeconds, longClipSeconds) : clipSeconds; }
};

Settings LoadSettings();
void SaveSettings(const Settings& s);
bool SettingsFileExists();
std::wstring DefaultSaveFolder();
std::wstring HotkeyToString(UINT mods, UINT vk);
bool SetStartWithWindows(bool enable);
// True if changing from a to b needs the recorder restarted.
bool RecordingSettingsDiffer(const Settings& a, const Settings& b);

struct MonitorEntry {
    std::wstring device;  // \\.\DISPLAY1
    int number = 0;       // 1, 2, ... (as Windows numbers them)
    int width = 0, height = 0;
    bool primary = false;
    HMONITOR handle = nullptr;
};
std::vector<MonitorEntry> ListMonitors();
// The monitor to record: the one named in settings if it's connected, else the main monitor.
HMONITOR FindMonitor(const std::wstring& device);

// Main app window (status + settings + clips). On "Apply" it posts WM_APP_APPLY_SETTINGS
// with a new Settings*. Closing it (X) only hides the app to the tray and posts
// WM_APP_SETTINGS_CLOSED. While a hotkey box has focus it posts
// WM_APP_HOTKEY_EDITING (wParam 1/0) so the global hotkeys can be paused.
void ShowSettingsWindow(HWND notify, const Settings& current, const std::vector<std::wstring>& gpus);
void SetSettingsWindowStatus(const std::wstring& text, bool recording);
void RefreshClipsList();  // call after a clip is saved
HWND GetSettingsWindow();
