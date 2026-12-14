#include "trim.h"

#include <commctrl.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "propsys.lib")

HRESULT GetMp4Duration(const std::wstring& path, double& seconds) {
    seconds = 0;
    ComPtr<IMFSourceReader> r;
    HR_CHECK(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &r));
    PROPVARIANT pv;
    PropVariantInit(&pv);
    HR_CHECK(r->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv));
    seconds = (double)pv.uhVal.QuadPart / kHnsPerSec;
    PropVariantClear(&pv);
    return S_OK;
}

HRESULT TrimMp4(const std::wstring& src, const std::wstring& dst, double startSec, double endSec) {
    ComPtr<IMFSourceReader> r;
    HR_CHECK(MFCreateSourceReaderFromURL(src.c_str(), nullptr, &r));

    ComPtr<IMFAttributes> wa;
    HR_CHECK(MFCreateAttributes(&wa, 2));
    wa->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    wa->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    ComPtr<IMFSinkWriter> w;
    HR_CHECK(MFCreateSinkWriterFromURL(dst.c_str(), nullptr, wa.Get(), &w));

    struct Stream {
        DWORD reader, writer;
        bool video, done;
    };
    std::vector<Stream> streams;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> t;
        HRESULT hr = r->GetNativeMediaType(i, 0, &t);
        if (hr == MF_E_INVALIDSTREAMNUMBER) break;
        HR_CHECK(hr);
        GUID major{};
        t->GetMajorType(&major);
        if (major != MFMediaType_Video && major != MFMediaType_Audio) {
            r->SetStreamSelection(i, FALSE);
            continue;
        }
        // Pass the compressed data straight through: input type == output type, nothing is re-encoded.
        HR_CHECK(r->SetStreamSelection(i, TRUE));
        HR_CHECK(r->SetCurrentMediaType(i, nullptr, t.Get()));
        DWORD wi = 0;
        HR_CHECK(w->AddStream(t.Get(), &wi));
        HR_CHECK(w->SetInputMediaType(wi, t.Get(), nullptr));
        streams.push_back({i, wi, major == MFMediaType_Video, false});
    }
    const bool hasVideo = std::any_of(streams.begin(), streams.end(), [](const Stream& s) { return s.video; });
    if (!hasVideo) return MF_E_INVALIDMEDIATYPE;

    PROPVARIANT pos;
    InitPropVariantFromInt64((LONGLONG)(startSec * kHnsPerSec), &pos);
    HR_CHECK(r->SetCurrentPosition(GUID_NULL, pos));
    PropVariantClear(&pos);

    HR_CHECK(w->BeginWriting());
    const LONGLONG endT = (LONGLONG)(endSec * kHnsPerSec);
    LONGLONG base = -1;  // time of the first video keyframe = new zero
    std::vector<std::pair<DWORD, ComPtr<IMFSample>>> pendingAudio;  // audio read before the first video frame

    auto write = [&](DWORD writer, IMFSample* s) -> HRESULT {
        LONGLONG ts = 0;
        s->GetSampleTime(&ts);
        if (ts < base) return S_OK;
        s->SetSampleTime(ts - base);
        return w->WriteSample(writer, s);
    };

    while (std::any_of(streams.begin(), streams.end(), [](const Stream& s) { return !s.done; })) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        HR_CHECK(r->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &s));
        auto st = std::find_if(streams.begin(), streams.end(), [&](const Stream& x) { return x.reader == idx; });
        if (st == streams.end()) continue;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            st->done = true;
            continue;
        }
        if (!s || st->done) continue;
        if (ts > endT) {
            st->done = true;
            r->SetStreamSelection(idx, FALSE);
            continue;
        }
        if (base < 0) {
            if (!st->video) {
                pendingAudio.push_back({st->writer, s});
                continue;
            }
            base = ts;
            for (auto& [wi, as] : pendingAudio) HR_CHECK(write(wi, as.Get()));
            pendingAudio.clear();
        }
        HR_CHECK(write(st->writer, s.Get()));
    }
    HR_CHECK(w->Finalize());
    return S_OK;
}

// ---------------------------------------------------------------------------
// Trim window
// ---------------------------------------------------------------------------
namespace {

enum { IDT_START = 201, IDT_END, IDT_STARTLBL, IDT_ENDLBL, IDT_LENLBL, IDT_PLAY, IDT_SAVE, IDT_CANCEL };

struct TrimState {
    HWND wnd = nullptr;
    HFONT font = nullptr;
    int dpi = 96;
    std::wstring path, result;
    double duration = 0;
    bool done = false;
};
TrimState* g_t = nullptr;

int S(int v) { return MulDiv(v, g_t->dpi, 96); }

HWND Ctl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_t->wnd,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_t->font, TRUE);
    return c;
}

double Pos(int id) { return SendDlgItemMessageW(g_t->wnd, id, TBM_GETPOS, 0, 0) / 10.0; }

void UpdateLabels() {
    wchar_t b[64];
    swprintf_s(b, L"Start: %.1f s", Pos(IDT_START));
    SetDlgItemTextW(g_t->wnd, IDT_STARTLBL, b);
    swprintf_s(b, L"End: %.1f s", Pos(IDT_END));
    SetDlgItemTextW(g_t->wnd, IDT_ENDLBL, b);
    swprintf_s(b, L"New clip length: about %.1f s", Pos(IDT_END) - Pos(IDT_START));
    SetDlgItemTextW(g_t->wnd, IDT_LENLBL, b);
}

std::wstring TrimmedName(const std::wstring& path) {
    std::wstring stem = path.substr(0, path.size() - 4);  // strip ".mp4"
    for (int n = 1;; ++n) {
        std::wstring p = stem + (n == 1 ? L"_trim" : L"_trim" + std::to_wstring(n)) + L".mp4";
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return p;
    }
}

LRESULT CALLBACK TrimProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_HSCROLL: {
            // keep at least 1 s between start and end
            int s = (int)SendDlgItemMessageW(hwnd, IDT_START, TBM_GETPOS, 0, 0);
            int e = (int)SendDlgItemMessageW(hwnd, IDT_END, TBM_GETPOS, 0, 0);
            if (e - s < 10) {
                if ((HWND)lp == GetDlgItem(hwnd, IDT_START))
                    SendDlgItemMessageW(hwnd, IDT_START, TBM_SETPOS, TRUE, std::max(0, e - 10));
                else
                    SendDlgItemMessageW(hwnd, IDT_END, TBM_SETPOS, TRUE, s + 10);
            }
            UpdateLabels();
            return 0;
        }
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDT_PLAY: ShellExecuteW(hwnd, L"open", g_t->path.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return 0;
                case IDOK:
                case IDT_SAVE: {
                    std::wstring dst = TrimmedName(g_t->path);
                    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
                    HRESULT hr = TrimMp4(g_t->path, dst, Pos(IDT_START), Pos(IDT_END));
                    SetCursor(old);
                    Log(L"Trim %s [%.1f-%.1f] -> %s: 0x%08X", g_t->path.c_str(), Pos(IDT_START), Pos(IDT_END), dst.c_str(),
                        (unsigned)hr);
                    if (FAILED(hr)) {
                        DeleteFileW(dst.c_str());
                        wchar_t b[160];
                        swprintf_s(b, L"Couldn't trim this clip (error 0x%08X).", (unsigned)hr);
                        MessageBoxW(hwnd, b, L"Replay", MB_ICONWARNING);
                        return 0;
                    }
                    g_t->result = dst;
                    DestroyWindow(hwnd);
                    return 0;
                }
                case IDCANCEL:
                case IDT_CANCEL: DestroyWindow(hwnd); return 0;
            }
            break;
        case WM_CTLCOLORSTATIC: {
            HDC dc = (HDC)wp;
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
        }
        case WM_CLOSE: DestroyWindow(hwnd); return 0;
        case WM_DESTROY: g_t->done = true; return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

std::wstring ShowTrimDialog(HWND owner, const std::wstring& path, HFONT font, int dpi) {
    double dur = 0;
    if (FAILED(GetMp4Duration(path, dur)) || dur < 1.5) {
        MessageBoxW(owner, L"This clip can't be trimmed (it's too short or not a Replay clip).", L"Replay", MB_ICONWARNING);
        return L"";
    }
    TrimState st;
    st.font = font;
    st.dpi = dpi;
    st.path = path;
    st.duration = dur;
    g_t = &st;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = TrimProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = L"ReplayTrimWindow";
        RegisterClassExW(&wc);
        registered = true;
    }
    const DWORD style = WS_CAPTION | WS_SYSMENU;
    RECT rc{0, 0, MulDiv(480, dpi, 96), MulDiv(300, dpi, 96)};
    AdjustWindowRectExForDpi(&rc, style, FALSE, WS_EX_DLGMODALFRAME, (UINT)dpi);
    RECT orc{};
    GetWindowRect(owner, &orc);
    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    st.wnd = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT, L"ReplayTrimWindow", L"Trim clip", style,
                             orc.left + (orc.right - orc.left - w) / 2, orc.top + (orc.bottom - orc.top - h) / 2, w, h,
                             owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!st.wnd) {
        g_t = nullptr;
        return L"";
    }

    std::wstring name = path.substr(path.find_last_of(L'\\') + 1);
    wchar_t info[400];
    swprintf_s(info, L"%s   (%.1f s)", name.c_str(), dur);
    Ctl(L"STATIC", info, SS_LEFT | SS_ENDELLIPSIS, 20, 16, 440, 20, 0);

    const int ticks = (int)std::floor(dur * 10);
    auto slider = [&](int id, int lblId, int y, int pos) {
        Ctl(L"STATIC", L"", SS_LEFT, 20, y, 200, 20, lblId);
        HWND tb = Ctl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, 14, y + 20, 452, 30, id);
        SendMessageW(tb, TBM_SETRANGEMIN, FALSE, 0);
        SendMessageW(tb, TBM_SETRANGEMAX, FALSE, ticks);
        SendMessageW(tb, TBM_SETLINESIZE, 0, 1);
        SendMessageW(tb, TBM_SETPAGESIZE, 0, 10);
        SendMessageW(tb, TBM_SETPOS, TRUE, pos);
    };
    slider(IDT_START, IDT_STARTLBL, 48, 0);
    slider(IDT_END, IDT_ENDLBL, 104, ticks);
    Ctl(L"STATIC", L"", SS_LEFT, 20, 162, 440, 20, IDT_LENLBL);
    Ctl(L"STATIC", L"Saves a new copy and keeps the original. The start may move up to 1 s earlier so the quality stays perfect (no re-encoding).",
        SS_LEFT, 20, 186, 440, 40, 0);
    Ctl(L"BUTTON", L"Play original", BS_PUSHBUTTON | WS_TABSTOP, 20, 248, 120, 32, IDT_PLAY);
    Ctl(L"BUTTON", L"Save trimmed copy", BS_DEFPUSHBUTTON | WS_TABSTOP, 222, 248, 150, 32, IDT_SAVE);
    Ctl(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, 380, 248, 80, 32, IDT_CANCEL);
    UpdateLabels();

    EnableWindow(owner, FALSE);
    ShowWindow(st.wnd, SW_SHOWNORMAL);
    MSG msg;
    while (!st.done) {
        if (!GetMessageW(&msg, nullptr, 0, 0)) {  // app is quitting
            PostQuitMessage((int)msg.wParam);
            break;
        }
        if (IsDialogMessageW(st.wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    g_t = nullptr;
    return st.result;
}
