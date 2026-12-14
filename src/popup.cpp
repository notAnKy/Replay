#include "popup.h"

#include <dwmapi.h>
#include <shellscalingapi.h>

#include <algorithm>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shcore.lib")

namespace {

constexpr UINT_PTR kHideTimer = 1, kFadeTimer = 2;
constexpr BYTE kAlpha = 235;

HWND g_popup = nullptr;
HICON g_dot = nullptr;
std::wstring g_title, g_detail;
bool g_error = false;
int g_alpha = kAlpha;
UINT g_dpi = 96;
HMONITOR g_monitor = nullptr;

int S(int v) { return MulDiv(v, (int)g_dpi, 96); }

HFONT MakeFont(int pt, int weight) {
    NONCLIENTMETRICSW ncm{sizeof(ncm)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, g_dpi);
    LOGFONTW lf = ncm.lfMessageFont;
    lf.lfHeight = -MulDiv(pt, (int)g_dpi, 72);
    lf.lfWeight = weight;
    lf.lfQuality = CLEARTYPE_QUALITY;
    return CreateFontIndirectW(&lf);
}

void Paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);

    HBRUSH bg = CreateSolidBrush(RGB(28, 28, 32));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);

    const int dot = S(14);
    const int x = S(14);
    DrawIconEx(dc, x, (rc.bottom - dot) / 2, g_dot, dot, dot, 0, nullptr, DI_NORMAL);

    SetBkMode(dc, TRANSPARENT);
    HFONT titleFont = MakeFont(10, FW_SEMIBOLD);
    HFONT detailFont = MakeFont(9, FW_NORMAL);

    RECT tr = rc;
    tr.left = x + dot + S(10);
    tr.right -= S(12);
    HGDIOBJ old = SelectObject(dc, titleFont);
    SetTextColor(dc, g_error ? RGB(255, 110, 110) : RGB(245, 245, 245));
    SIZE ts{};
    GetTextExtentPoint32W(dc, g_title.c_str(), (int)g_title.size(), &ts);
    DrawTextW(dc, g_title.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);

    if (!g_detail.empty()) {
        SelectObject(dc, detailFont);
        SetTextColor(dc, RGB(160, 160, 168));
        RECT dr = tr;
        dr.left += ts.cx + S(8);
        DrawTextW(dc, g_detail.c_str(), -1, &dr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    SelectObject(dc, old);
    DeleteObject(titleFont);
    DeleteObject(detailFont);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK PopupProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: Paint(hwnd); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST: return HTTRANSPARENT;
        case WM_TIMER:
            if (wp == kHideTimer) {
                KillTimer(hwnd, kHideTimer);
                SetTimer(hwnd, kFadeTimer, 16, nullptr);  // ~150 ms fade, then nothing runs at all
            } else if (wp == kFadeTimer) {
                g_alpha -= 26;
                if (g_alpha <= 0) {
                    KillTimer(hwnd, kFadeTimer);
                    ShowWindow(hwnd, SW_HIDE);
                } else {
                    SetLayeredWindowAttributes(hwnd, 0, (BYTE)g_alpha, LWA_ALPHA);
                }
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

void PopupInit(HICON dotIcon) {
    g_dot = dotIcon;
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = PopupProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ReplayPopup";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    // TOOLWINDOW: not in taskbar/Alt-Tab. NOACTIVATE: never steals focus from the game.
    // TRANSPARENT + LAYERED: mouse clicks go straight through it.
    g_popup = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                              wc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr);
    DWM_WINDOW_CORNER_PREFERENCE round = DWMWCP_ROUNDSMALL;
    DwmSetWindowAttribute(g_popup, DWMWA_WINDOW_CORNER_PREFERENCE, &round, sizeof(round));
}

void PopupSetMonitor(HMONITOR monitor) { g_monitor = monitor; }

void PopupShow(const std::wstring& title, const std::wstring& detail, bool error, UINT showMs) {
    if (!g_popup) return;
    g_title = title;
    g_detail = detail;
    g_error = error;

    HMONITOR mon = g_monitor ? g_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(mon, &mi)) {  // that monitor was unplugged
        mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        GetMonitorInfoW(mon, &mi);
    }
    GetMonitorInfoW(mon, &mi);
    UINT dx = 96, dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy))) g_dpi = dx;

    // Size to the text, small and compact.
    HDC dc = GetDC(g_popup);
    HFONT tf = MakeFont(10, FW_SEMIBOLD), df = MakeFont(9, FW_NORMAL);
    SIZE ts{}, ds{};
    HGDIOBJ old = SelectObject(dc, tf);
    GetTextExtentPoint32W(dc, title.c_str(), (int)title.size(), &ts);
    SelectObject(dc, df);
    if (!detail.empty()) GetTextExtentPoint32W(dc, detail.c_str(), (int)detail.size(), &ds);
    SelectObject(dc, old);
    DeleteObject(tf);
    DeleteObject(df);
    ReleaseDC(g_popup, dc);

    const int w = std::min<int>(S(14) + S(14) + S(10) + ts.cx + (detail.empty() ? 0 : S(8) + ds.cx) + S(14), S(420));
    const int h = S(34);
    const int x = mi.rcMonitor.right - w - S(16);
    const int y = mi.rcMonitor.top + S(16);

    KillTimer(g_popup, kHideTimer);
    KillTimer(g_popup, kFadeTimer);
    g_alpha = kAlpha;
    SetLayeredWindowAttributes(g_popup, 0, kAlpha, LWA_ALPHA);
    SetWindowPos(g_popup, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(g_popup, nullptr, TRUE);
    UpdateWindow(g_popup);
    SetTimer(g_popup, kHideTimer, showMs, nullptr);
}
