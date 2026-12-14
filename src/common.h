#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// All timestamps in this app are QueryPerformanceCounter time in 100 ns units
// (the same clock Windows uses for capture frames and WASAPI audio packets).
constexpr int64_t kHnsPerSec = 10000000LL;

// Messages posted to the main (tray) window.
constexpr UINT WM_APP_TRAY             = WM_APP + 1;
constexpr UINT WM_APP_CLIP_SAVED       = WM_APP + 2;  // wParam: 1 ok / 0 failed, lParam: std::wstring* (path or error)
constexpr UINT WM_APP_APPLY_SETTINGS   = WM_APP + 3;  // lParam: Settings*
constexpr UINT WM_APP_SETTINGS_CLOSED  = WM_APP + 4;
constexpr UINT WM_APP_RESTART          = WM_APP + 5;  // recorder hit a fatal error, restart it
constexpr UINT WM_APP_HOTKEY_EDITING   = WM_APP + 6;  // wParam 1: hotkey box focused, 0: left
constexpr UINT WM_APP_OPEN_FOLDER      = WM_APP + 7;

void LogInit(const std::wstring& path);
void Log(const wchar_t* fmt, ...);
int64_t NowHns();
std::wstring AppDataDir();  // %APPDATA%\Replay (created if missing)

#define HR_CHECK(expr)                                                                  \
    do {                                                                                \
        HRESULT hr_ = (expr);                                                           \
        if (FAILED(hr_)) {                                                              \
            Log(L"%S failed: 0x%08X (%S:%d)", #expr, (unsigned)hr_, __FILE__, __LINE__); \
            return hr_;                                                                 \
        }                                                                               \
    } while (0)

// Video format of the saved clips.
enum class Codec : int { H264 = 0, HEVC = 1, AV1 = 2 };
inline const wchar_t* CodecName(Codec c) { return c == Codec::HEVC ? L"HEVC" : c == Codec::AV1 ? L"AV1" : L"H.264"; }
// Same visual quality needs less data with newer formats.
inline double CodecBitrateFactor(Codec c) { return c == Codec::HEVC ? 0.70 : c == Codec::AV1 ? 0.60 : 1.0; }

// One encoded video frame (H.264/HEVC: Annex B, AV1: OBUs), kept in RAM in the replay buffer.
struct VideoPacket {
    std::vector<uint8_t> data;
    int64_t time = 0;      // presentation time, QPC 100 ns
    int64_t duration = 0;  // 100 ns
    bool key = false;      // IDR frame
};
using PacketPtr = std::shared_ptr<const VideoPacket>;
