#include "settings.h"
#include "trim.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <regex>

#pragma comment(lib, "uxtheme.lib")

namespace {

enum {
    IDC_CLIP = 101, IDC_RES, IDC_FPS, IDC_QUALITY, IDC_GPU, IDC_HOTKEY, IDC_FOLDER, IDC_BROWSE,
    IDC_AUDIO, IDC_CURSOR, IDC_SOUND, IDC_STARTUP, IDC_SAVE, IDC_CANCEL, IDC_STATUS, IDC_OPENFOLDER,
    IDC_MONITOR, IDC_LONG_ON, IDC_LONG_LEN, IDC_LONG_HOTKEY,
    IDC_CLIPS, IDC_PLAY, IDC_TRIM, IDC_DELETE, IDC_CLIPS_TITLE, IDC_DEFAULTS, IDC_CODEC, IDC_GAMENAME, IDC_MIC,
};

const int kClips[] = {10, 15, 20, 30, 45, 60, 90, 120, 180};
const int kLongClips[] = {30, 45, 60, 90, 120, 180, 300};
const int kHeights[] = {2160, 1440, 1080, 900, 720, 480};
struct Quality { int mbps; const wchar_t* name; };
// mbps = H.264 bitrate; HEVC/AV1 automatically use less for the same quality (status line shows the real value).
const Quality kQualities[] = {{8, L"Low"}, {15, L"Medium"}, {20, L"High (recommended)"},
                              {30, L"Very high"}, {50, L"Ultra"}};

HWND g_wnd = nullptr;
HWND g_notify = nullptr;
HFONT g_font = nullptr;
HFONT g_titleFont = nullptr;
HFONT g_headFont = nullptr;
Settings g_edit;
std::vector<std::wstring> g_gpus;
std::vector<int> g_heightChoices;          // parallel to the resolution combo
std::vector<MonitorEntry> g_monitors;      // parallel to the monitor combo (index 0 = "main monitor")
int g_dpi = 96;
std::wstring g_statusText = L"Starting...";
bool g_recording = false;

struct ClipFile {
    std::wstring path, label, size;
    FILETIME written{};
};
std::vector<ClipFile> g_clipFiles;

int S(int v) { return MulDiv(v, g_dpi, 96); }

HWND Ctl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_wnd,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return c;
}

void Label(const wchar_t* text, int y) { Ctl(L"STATIC", text, SS_LEFT | SS_CENTERIMAGE, 20, y, 120, 24, 0); }

HWND Combo(int id, int y, int x = 145, int w = 300) {
    return Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, x, y, w, 300, id);
}

void AddItem(HWND combo, const std::wstring& s) { SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)s.c_str()); }
int Sel(int id) { return (int)SendDlgItemMessageW(g_wnd, id, CB_GETCURSEL, 0, 0); }
void SetSel(int id, int i) { SendDlgItemMessageW(g_wnd, id, CB_SETCURSEL, i, 0); }
bool Checked(int id) { return IsDlgButtonChecked(g_wnd, id) == BST_CHECKED; }

BYTE ModsToHotkeyFlags(UINT mods) {
    BYTE f = 0;
    if (mods & MOD_SHIFT) f |= HOTKEYF_SHIFT;
    if (mods & MOD_CONTROL) f |= HOTKEYF_CONTROL;
    if (mods & MOD_ALT) f |= HOTKEYF_ALT;
    return f;
}

UINT HotkeyFlagsToMods(BYTE f) {
    UINT m = 0;
    if (f & HOTKEYF_SHIFT) m |= MOD_SHIFT;
    if (f & HOTKEYF_CONTROL) m |= MOD_CONTROL;
    if (f & HOTKEYF_ALT) m |= MOD_ALT;
    return m;
}

template <size_t N>
int Nearest(const int (&values)[N], int v) {
    int best = 0;
    for (int i = 0; i < (int)N; ++i)
        if (std::abs(values[i] - v) < std::abs(values[best] - v)) best = i;
    return best;
}

void BrowseFolder() {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Choose where to save clips");

    // Open in the folder that's in the box now (or its nearest existing parent), not Documents.
    wchar_t cur[MAX_PATH * 2] = {};
    GetDlgItemTextW(g_wnd, IDC_FOLDER, cur, (int)std::size(cur));
    std::wstring start = cur;
    while (!start.empty()) {
        DWORD a = GetFileAttributesW(start.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) break;
        size_t slash = start.find_last_of(L"\\/");
        if (slash == std::wstring::npos) {
            start.clear();
            break;
        }
        start.resize(slash);
    }
    if (start.size() == 2 && start[1] == L':') start += L"\\";  // "C:" -> "C:\"
    ComPtr<IShellItem> folder;
    if (!start.empty() && SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&folder))))
        dlg->SetFolder(folder.Get());

    if (FAILED(dlg->Show(g_wnd))) return;
    ComPtr<IShellItem> item;
    if (FAILED(dlg->GetResult(&item))) return;
    PWSTR path = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        SetDlgItemTextW(g_wnd, IDC_FOLDER, path);
        CoTaskMemFree(path);
    }
}

// While a hotkey box has focus, pause the global hotkeys so the box can record the key combo.
LRESULT CALLBACK HotkeyBoxProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_SETFOCUS) PostMessageW(g_notify, WM_APP_HOTKEY_EDITING, 1, 0);
    if (msg == WM_KILLFOCUS) PostMessageW(g_notify, WM_APP_HOTKEY_EDITING, 0, 0);
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, HotkeyBoxProc, 1);
    return DefSubclassProc(h, msg, wp, lp);
}

HWND HotkeyBox(int id, int x, int y, int w, UINT mods, UINT vk) {
    HWND hk = Ctl(HOTKEY_CLASSW, L"", WS_BORDER | WS_TABSTOP, x, y, w, 26, id);
    SendMessageW(hk, HKM_SETHOTKEY, MAKEWORD((BYTE)vk, ModsToHotkeyFlags(mods)), 0);
    SetWindowSubclass(hk, HotkeyBoxProc, 1, 0);
    return hk;
}

// Resolution choices depend on which monitor is selected.
void FillResolutions(int nativeW, int nativeH, int wantHeight) {
    HWND c = GetDlgItem(g_wnd, IDC_RES);
    SendMessageW(c, CB_RESETCONTENT, 0, 0);
    g_heightChoices.clear();
    AddItem(c, L"Native (" + std::to_wstring(nativeW) + L"x" + std::to_wstring(nativeH) + L")");
    g_heightChoices.push_back(0);
    int sel = 0;
    for (int h : kHeights) {
        if (h >= nativeH) continue;
        int w = nativeH > 0 ? (int)((int64_t)nativeW * h / nativeH) & ~1 : h * 16 / 9;
        AddItem(c, std::to_wstring(h) + L"p (" + std::to_wstring(w) + L"x" + std::to_wstring(h) + L")");
        if (h == wantHeight) sel = (int)g_heightChoices.size();
        g_heightChoices.push_back(h);
    }
    SetSel(IDC_RES, sel);
}

const MonitorEntry* SelectedMonitor() {
    int i = Sel(IDC_MONITOR);
    if (i >= 1 && i - 1 < (int)g_monitors.size()) return &g_monitors[i - 1];
    for (auto& m : g_monitors)
        if (m.primary) return &m;
    return g_monitors.empty() ? nullptr : &g_monitors[0];
}

void OnMonitorChanged() {
    int keep = g_heightChoices.empty() ? g_edit.outputHeight : g_heightChoices[std::max(0, Sel(IDC_RES))];
    if (auto* m = SelectedMonitor()) FillResolutions(m->width, m->height, keep);
}

void UpdateLongControls() {
    const bool on = Checked(IDC_LONG_ON);
    EnableWindow(GetDlgItem(g_wnd, IDC_LONG_LEN), on);
    EnableWindow(GetDlgItem(g_wnd, IDC_LONG_HOTKEY), on);
}

// ---------------- clips list ----------------

std::wstring FormatSize(ULONGLONG bytes) {
    wchar_t b[32];
    if (bytes >= 1024ull * 1024 * 1024) swprintf_s(b, L"%.1f GB", bytes / (1024.0 * 1024 * 1024));
    else swprintf_s(b, L"%.1f MB", bytes / (1024.0 * 1024));
    return b;
}

void LoadClips() {
    g_clipFiles.clear();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_edit.saveFolder + L"\\*.mp4").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        ClipFile c;
        c.path = g_edit.saveFolder + L"\\" + fd.cFileName;
        c.written = fd.ftLastWriteTime;
        c.size = FormatSize(((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
        SYSTEMTIME utc, st;
        FileTimeToSystemTime(&fd.ftLastWriteTime, &utc);
        SystemTimeToTzSpecificLocalTime(nullptr, &utc, &st);
        wchar_t date[64], time[32];
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"d MMM yyyy", date, 64, nullptr);
        GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"HH:mm:ss", time, 32);
        // Our names look like "<Game>_YYYY-MM-DD_HH-MM-SS[_2][_trim[N]].mp4"
        static const std::wregex ours(LR"(^(.+)_\d{4}-\d{2}-\d{2}_\d{2}-\d{2}-\d{2}(_\d+)?(_trim\d*)?\.mp4$)",
                                      std::regex::icase);
        std::wsmatch mt;
        const std::wstring name = fd.cFileName;
        if (std::regex_match(name, mt, ours)) {
            const std::wstring game = mt[1].str();
            c.label = (_wcsicmp(game.c_str(), L"Replay") == 0 ? L"" : game + L"   ·   ") + date + L"  " + time;
            if (mt[3].matched) c.label += L"  (trimmed)";
        } else {
            c.label = name;  // not one of ours: show the file name
        }
        g_clipFiles.push_back(std::move(c));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(g_clipFiles.begin(), g_clipFiles.end(),
              [](const ClipFile& a, const ClipFile& b) { return CompareFileTime(&a.written, &b.written) > 0; });
    if (g_clipFiles.size() > 500) g_clipFiles.resize(500);
}

int SelectedClip() {
    return (int)SendDlgItemMessageW(g_wnd, IDC_CLIPS, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED);
}

void UpdateClipButtons() {
    const bool sel = SelectedClip() >= 0;
    EnableWindow(GetDlgItem(g_wnd, IDC_PLAY), sel);
    EnableWindow(GetDlgItem(g_wnd, IDC_TRIM), sel);
    EnableWindow(GetDlgItem(g_wnd, IDC_DELETE), sel);
}

void FillClipsList(const std::wstring& selectPath = L"") {
    if (!g_wnd) return;
    LoadClips();
    HWND lv = GetDlgItem(g_wnd, IDC_CLIPS);
    SendMessageW(lv, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(lv);
    int selectIdx = -1;
    for (int i = 0; i < (int)g_clipFiles.size(); ++i) {
        LVITEMW it{};
        it.mask = LVIF_TEXT;
        it.iItem = i;
        it.pszText = const_cast<wchar_t*>(g_clipFiles[i].label.c_str());
        ListView_InsertItem(lv, &it);
        ListView_SetItemText(lv, i, 1, const_cast<wchar_t*>(g_clipFiles[i].size.c_str()));
        if (!selectPath.empty() && _wcsicmp(g_clipFiles[i].path.c_str(), selectPath.c_str()) == 0) selectIdx = i;
    }
    if (selectIdx >= 0) {
        ListView_SetItemState(lv, selectIdx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(lv, selectIdx, FALSE);
    }
    SendMessageW(lv, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(lv, nullptr, TRUE);
    std::wstring title = L"Your clips (" + std::to_wstring(g_clipFiles.size()) + L")";
    SetDlgItemTextW(g_wnd, IDC_CLIPS_TITLE, title.c_str());
    UpdateClipButtons();
}

void PlayClip() {
    int i = SelectedClip();
    if (i >= 0 && i < (int)g_clipFiles.size())
        ShellExecuteW(g_wnd, L"open", g_clipFiles[i].path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void TrimClip() {
    int i = SelectedClip();
    if (i < 0 || i >= (int)g_clipFiles.size()) return;
    std::wstring out = ShowTrimDialog(g_wnd, g_clipFiles[i].path, g_font, g_dpi);
    if (!out.empty()) FillClipsList(out);
}

void DeleteClip() {
    int i = SelectedClip();
    if (i < 0 || i >= (int)g_clipFiles.size()) return;
    std::wstring msg = L"Move this clip to the Recycle Bin?\n\n" + g_clipFiles[i].label;
    if (MessageBoxW(g_wnd, msg.c_str(), L"Delete clip", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
    std::wstring from = g_clipFiles[i].path;
    from.push_back(L'\0');  // double-null terminated list
    SHFILEOPSTRUCTW op{};
    op.hwnd = g_wnd;
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;  // Recycle Bin, so it can be restored
    if (SHFileOperationW(&op) != 0) MessageBoxW(g_wnd, L"Couldn't delete the clip.", L"Replay", MB_ICONWARNING);
    FillClipsList();
}

// ---------------- layout ----------------

void BuildControls() {
    g_monitors = ListMonitors();

    HWND title = Ctl(L"STATIC", L"Replay", SS_LEFT, 20, 14, 400, 30, 0);
    SendMessageW(title, WM_SETFONT, (WPARAM)g_titleFont, TRUE);
    Ctl(L"STATIC", g_statusText.c_str(), SS_LEFT | SS_ENDELLIPSIS, 20, 48, 820, 20, IDC_STATUS);

    int y = 84;
    const int row = 36;

    Label(L"Monitor", y);
    HWND c = Combo(IDC_MONITOR, y);
    AddItem(c, L"Main monitor");
    int monSel = 0;
    for (size_t i = 0; i < g_monitors.size(); ++i) {
        auto& m = g_monitors[i];
        AddItem(c, L"Display " + std::to_wstring(m.number) + L"  (" + std::to_wstring(m.width) + L"x" +
                       std::to_wstring(m.height) + (m.primary ? L", main)" : L")"));
        if (!g_edit.monitor.empty() && _wcsicmp(m.device.c_str(), g_edit.monitor.c_str()) == 0) monSel = (int)i + 1;
    }
    SetSel(IDC_MONITOR, monSel);
    y += row;

    Label(L"Clip length", y);
    c = Combo(IDC_CLIP, y);
    for (int v : kClips) AddItem(c, std::to_wstring(v) + L" seconds");
    SetSel(IDC_CLIP, Nearest(kClips, g_edit.clipSeconds));
    y += row;

    Label(L"Resolution", y);
    Combo(IDC_RES, y);
    if (auto* m = SelectedMonitor()) FillResolutions(m->width, m->height, g_edit.outputHeight);
    y += row;

    Label(L"Frame rate", y);
    c = Combo(IDC_FPS, y);
    AddItem(c, L"30 FPS");
    AddItem(c, L"60 FPS");
    SetSel(IDC_FPS, g_edit.fps == 30 ? 0 : 1);
    y += row;

    Label(L"Quality", y);
    c = Combo(IDC_QUALITY, y);
    int best = 0;
    for (int i = 0; i < (int)std::size(kQualities); ++i) {
        AddItem(c, kQualities[i].name);
        if (std::abs(kQualities[i].mbps - g_edit.bitrateMbps) < std::abs(kQualities[best].mbps - g_edit.bitrateMbps))
            best = i;
    }
    SetSel(IDC_QUALITY, best);
    y += row;

    Label(L"Video format", y);
    c = Combo(IDC_CODEC, y);
    AddItem(c, L"H.264  (plays everywhere, Discord)");
    AddItem(c, L"HEVC  (~30% smaller files)");
    AddItem(c, L"AV1  (~40% smaller, RTX 40/50)");
    SetSel(IDC_CODEC, (int)g_edit.codec);
    y += row;

    Label(L"Encoder GPU", y);
    c = Combo(IDC_GPU, y);
    AddItem(c, L"Automatic (fastest GPU)");
    int gpuSel = 0;
    for (size_t i = 0; i < g_gpus.size(); ++i) {
        AddItem(c, g_gpus[i]);
        if (g_gpus[i] == g_edit.gpuName) gpuSel = (int)i + 1;
    }
    SetSel(IDC_GPU, gpuSel);
    y += row;

    Label(L"Save hotkey", y);
    HotkeyBox(IDC_HOTKEY, 145, y, 300, g_edit.hotkeyMods, g_edit.hotkeyVk);
    y += row;

    Label(L"Long clip key", y);
    Ctl(L"BUTTON", L"", BS_AUTOCHECKBOX | WS_TABSTOP, 145, y + 1, 22, 24, IDC_LONG_ON);
    CheckDlgButton(g_wnd, IDC_LONG_ON, g_edit.longClipEnabled ? BST_CHECKED : BST_UNCHECKED);
    c = Combo(IDC_LONG_LEN, y, 170, 105);
    for (int v : kLongClips) AddItem(c, std::to_wstring(v) + L" sec");
    SetSel(IDC_LONG_LEN, Nearest(kLongClips, g_edit.longClipSeconds));
    HotkeyBox(IDC_LONG_HOTKEY, 281, y, 164, g_edit.longHotkeyMods, g_edit.longHotkeyVk);
    UpdateLongControls();
    y += row;

    Label(L"Save clips to", y);
    Ctl(L"EDIT", g_edit.saveFolder.c_str(), ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 145, y, 215, 26, IDC_FOLDER);
    Ctl(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 365, y - 1, 80, 28, IDC_BROWSE);
    y += row + 8;

    auto check = [&](int id, const wchar_t* text, bool on) {
        // Only as wide as the box + its text, so clicking empty space next to it does nothing.
        HDC dc = GetDC(g_wnd);
        HGDIOBJ old = SelectObject(dc, g_font);
        SIZE ts{};
        GetTextExtentPoint32W(dc, text, (int)wcslen(text), &ts);
        SelectObject(dc, old);
        ReleaseDC(g_wnd, dc);
        const int boxAndGap = GetSystemMetricsForDpi(SM_CXMENUCHECK, (UINT)g_dpi) + S(8);
        const int widthDip = MulDiv(ts.cx + boxAndGap, 96, g_dpi) + 4;
        Ctl(L"BUTTON", text, BS_AUTOCHECKBOX | WS_TABSTOP, 20, y, std::min(widthDip, 425), 24, id);
        CheckDlgButton(g_wnd, id, on ? BST_CHECKED : BST_UNCHECKED);
        y += 28;
    };
    check(IDC_AUDIO, L"Record game / PC sound", g_edit.recordAudio);
    check(IDC_MIC, L"Record my mic (also saved on its own track)", g_edit.recordMic);
    check(IDC_CURSOR, L"Show mouse cursor in clips", g_edit.captureCursor);
    check(IDC_GAMENAME, L"Name clips after the game (e.g. Fortnite_...)", g_edit.nameAfterGame);
    check(IDC_SOUND, L"Play a sound when a clip is saved", g_edit.playSound);
    check(IDC_STARTUP, L"Start Replay when Windows starts", g_edit.startWithWindows);

    y += 12;
    Ctl(L"BUTTON", L"Restore defaults", BS_PUSHBUTTON | WS_TABSTOP, 20, y, 150, 30, IDC_DEFAULTS);
    Ctl(L"BUTTON", L"Apply", BS_DEFPUSHBUTTON | WS_TABSTOP, 335, y, 110, 30, IDC_SAVE);
    y += 46;
    Ctl(L"STATIC",
        L"The long clip key only uses more RAM (about 150 MB for 60 s), no extra CPU.\n"
        L"Closing this window keeps Replay running in the tray. Right-click the tray icon and pick \"Quit Replay\" to stop it.",
        SS_LEFT, 20, y, 820, 40, 0);

    // ---- right side: clips ----
    const int cx = 475, cw = 365;
    HWND head = Ctl(L"STATIC", L"Your clips", SS_LEFT, cx, 84, cw, 24, IDC_CLIPS_TITLE);
    SendMessageW(head, WM_SETFONT, (WPARAM)g_headFont, TRUE);
    HWND lv = Ctl(WC_LISTVIEWW, L"",
                  LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER | WS_BORDER | WS_TABSTOP, cx, 112,
                  cw, 482, IDC_CLIPS);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    SetWindowTheme(lv, L"Explorer", nullptr);
    LVCOLUMNW col{};
    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
    col.pszText = const_cast<wchar_t*>(L"Clip");
    col.cx = S(cw - 110);
    ListView_InsertColumn(lv, 0, &col);
    col.pszText = const_cast<wchar_t*>(L"Size");
    col.cx = S(85);
    col.fmt = LVCFMT_RIGHT;
    ListView_InsertColumn(lv, 1, &col);

    const int by = 602, bw = 84, gap = 9;
    Ctl(L"BUTTON", L"Play", BS_PUSHBUTTON | WS_TABSTOP, cx, by, bw, 30, IDC_PLAY);
    Ctl(L"BUTTON", L"Trim...", BS_PUSHBUTTON | WS_TABSTOP, cx + (bw + gap), by, bw, 30, IDC_TRIM);
    Ctl(L"BUTTON", L"Delete", BS_PUSHBUTTON | WS_TABSTOP, cx + 2 * (bw + gap), by, bw, 30, IDC_DELETE);
    Ctl(L"BUTTON", L"Folder", BS_PUSHBUTTON | WS_TABSTOP, cx + 3 * (bw + gap), by, bw, 30, IDC_OPENFOLDER);
    FillClipsList();
}

bool ReadControls(Settings& s) {
    s.clipSeconds = kClips[std::max(0, Sel(IDC_CLIP))];
    int r = std::max(0, Sel(IDC_RES));
    s.outputHeight = r < (int)g_heightChoices.size() ? g_heightChoices[r] : 0;
    s.fps = Sel(IDC_FPS) == 0 ? 30 : 60;
    s.bitrateMbps = kQualities[std::max(0, Sel(IDC_QUALITY))].mbps;
    s.codec = (Codec)std::clamp(Sel(IDC_CODEC), 0, 2);
    int g = Sel(IDC_GPU);
    s.gpuName = (g >= 1 && g - 1 < (int)g_gpus.size()) ? g_gpus[g - 1] : L"";
    int m = Sel(IDC_MONITOR);
    s.monitor = (m >= 1 && m - 1 < (int)g_monitors.size()) ? g_monitors[m - 1].device : L"";

    WORD hk = (WORD)SendDlgItemMessageW(g_wnd, IDC_HOTKEY, HKM_GETHOTKEY, 0, 0);
    if (LOBYTE(hk) == 0) {
        MessageBoxW(g_wnd, L"Please click the hotkey box and press the key combo you want (for example Alt+F10).",
                    L"Replay", MB_ICONWARNING);
        return false;
    }
    s.hotkeyVk = LOBYTE(hk);
    s.hotkeyMods = HotkeyFlagsToMods(HIBYTE(hk));

    s.longClipEnabled = Checked(IDC_LONG_ON);
    s.longClipSeconds = kLongClips[std::max(0, Sel(IDC_LONG_LEN))];
    WORD lhk = (WORD)SendDlgItemMessageW(g_wnd, IDC_LONG_HOTKEY, HKM_GETHOTKEY, 0, 0);
    if (s.longClipEnabled) {
        if (LOBYTE(lhk) == 0) {
            MessageBoxW(g_wnd, L"Please pick a key combo for the long clip (for example Alt+F9).", L"Replay", MB_ICONWARNING);
            return false;
        }
        if (lhk == hk) {
            MessageBoxW(g_wnd, L"The long clip key must be different from the save hotkey.", L"Replay", MB_ICONWARNING);
            return false;
        }
    }
    if (LOBYTE(lhk) != 0) {
        s.longHotkeyVk = LOBYTE(lhk);
        s.longHotkeyMods = HotkeyFlagsToMods(HIBYTE(lhk));
    }

    wchar_t folder[MAX_PATH * 2] = {};
    GetDlgItemTextW(g_wnd, IDC_FOLDER, folder, (int)std::size(folder));
    s.saveFolder = folder;
    while (!s.saveFolder.empty() && (s.saveFolder.back() == L'\\' || s.saveFolder.back() == L'/'))
        s.saveFolder.pop_back();
    if (s.saveFolder.empty()) s.saveFolder = DefaultSaveFolder();

    s.recordAudio = Checked(IDC_AUDIO);
    s.recordMic = Checked(IDC_MIC);
    s.captureCursor = Checked(IDC_CURSOR);
    s.nameAfterGame = Checked(IDC_GAMENAME);
    s.playSound = Checked(IDC_SOUND);
    s.startWithWindows = Checked(IDC_STARTUP);
    return true;
}

void RestoreDefaults() {
    if (MessageBoxW(g_wnd,
                    L"Put all settings back to their defaults?\n\n"
                    L"(20 s clips, native resolution, 60 FPS, High quality, Alt+F10, Videos\\Replay folder, "
                    L"game sound on, mic off, no save sound.)\n\nYour clips are not touched.",
                    L"Restore defaults", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return;
    Settings d;
    d.saveFolder = DefaultSaveFolder();
    const bool folderChanged = d.saveFolder != g_edit.saveFolder;
    g_edit = d;
    // Rebuild every control from the defaults, then apply them right away.
    HWND child;
    while ((child = GetWindow(g_wnd, GW_CHILD)) != nullptr) DestroyWindow(child);
    BuildControls();
    SetFocus(g_wnd);
    PostMessageW(g_notify, WM_APP_APPLY_SETTINGS, 0, (LPARAM) new Settings(d));
    if (folderChanged) FillClipsList();
}

LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDC_BROWSE: BrowseFolder(); return 0;
                case IDC_OPENFOLDER: PostMessageW(g_notify, WM_APP_OPEN_FOLDER, 0, 0); return 0;
                case IDC_PLAY: PlayClip(); return 0;
                case IDC_TRIM: TrimClip(); return 0;
                case IDC_DELETE: DeleteClip(); return 0;
                case IDC_LONG_ON: UpdateLongControls(); return 0;
                case IDC_DEFAULTS: RestoreDefaults(); return 0;
                case IDC_MONITOR:
                    if (HIWORD(wp) == CBN_SELCHANGE) OnMonitorChanged();
                    return 0;
                case IDOK:
                case IDC_SAVE: {
                    Settings s = g_edit;
                    if (!ReadControls(s)) return 0;
                    const bool folderChanged = s.saveFolder != g_edit.saveFolder;
                    g_edit = s;
                    PostMessageW(g_notify, WM_APP_APPLY_SETTINGS, 0, (LPARAM) new Settings(s));
                    if (folderChanged) FillClipsList();
                    return 0;
                }
                case IDCANCEL:
                case IDC_CANCEL: DestroyWindow(hwnd); return 0;
            }
            break;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
            // Clicked on empty space (or a label): take focus away from the hotkey box / any field.
            SetFocus(hwnd);
            return 0;
        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lp);
            if (nm->idFrom == IDC_CLIPS) {
                if (nm->code == NM_DBLCLK) PlayClip();
                if (nm->code == LVN_ITEMCHANGED) UpdateClipButtons();
                if (nm->code == LVN_KEYDOWN && reinterpret_cast<NMLVKEYDOWN*>(lp)->wVKey == VK_DELETE) DeleteClip();
            }
            break;
        }
        case WM_ACTIVATE:
            if (LOWORD(wp) != WA_INACTIVE && g_wnd) {
                // Pick up clips added/removed outside Replay (cheap: one folder listing).
                int sel = SelectedClip();
                std::wstring keep = (sel >= 0 && sel < (int)g_clipFiles.size()) ? g_clipFiles[sel].path : L"";
                FillClipsList(keep);
            }
            break;
        case WM_CTLCOLORSTATIC: {
            HDC dc = (HDC)wp;
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            const int id = GetDlgCtrlID((HWND)lp);
            if (id == IDC_STATUS)
                SetTextColor(dc, g_recording ? RGB(200, 30, 40) : RGB(110, 110, 110));
            else
                SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
        }
        case WM_CLOSE: DestroyWindow(hwnd); return 0;
        case WM_DESTROY:
            g_wnd = nullptr;
            if (g_font) DeleteObject(g_font);
            if (g_titleFont) DeleteObject(g_titleFont);
            if (g_headFont) DeleteObject(g_headFont);
            g_font = g_titleFont = g_headFont = nullptr;
            g_clipFiles.clear();
            PostMessageW(g_notify, WM_APP_SETTINGS_CLOSED, 0, 0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

HWND GetSettingsWindow() { return g_wnd; }

void RefreshClipsList() {
    if (!g_wnd) return;
    FillClipsList();
    // The newest clip (just saved) is first: select it so Play/Trim work right away.
    HWND lv = GetDlgItem(g_wnd, IDC_CLIPS);
    if (ListView_GetItemCount(lv) > 0) ListView_SetItemState(lv, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
}

void SetSettingsWindowStatus(const std::wstring& text, bool recording) {
    g_statusText = text;
    g_recording = recording;
    if (g_wnd) {
        HWND st = GetDlgItem(g_wnd, IDC_STATUS);
        SetWindowTextW(st, text.c_str());
        InvalidateRect(st, nullptr, TRUE);
    }
}

void ShowSettingsWindow(HWND notify, const Settings& current, const std::vector<std::wstring>& gpus) {
    if (g_wnd) {
        ShowWindow(g_wnd, SW_SHOWNORMAL);
        SetForegroundWindow(g_wnd);
        return;
    }
    g_notify = notify;
    g_edit = current;
    g_gpus = gpus;

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = SettingsProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = L"ReplaySettingsWindow";
        wc.hIcon = (HICON)SendMessageW(notify, WM_GETICON, ICON_BIG, 0);
        wc.hIconSm = (HICON)SendMessageW(notify, WM_GETICON, ICON_SMALL, 0);
        RegisterClassExW(&wc);
        registered = true;
    }

    const DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    g_wnd = CreateWindowExW(WS_EX_CONTROLPARENT | WS_EX_APPWINDOW, L"ReplaySettingsWindow", L"Replay", style,
                            CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_wnd) return;
    g_dpi = (int)GetDpiForWindow(g_wnd);

    NONCLIENTMETRICSW ncm{sizeof(ncm)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, (UINT)g_dpi);
    ncm.lfMessageFont.lfHeight = -MulDiv(10, g_dpi, 72);
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW tf = ncm.lfMessageFont;
    tf.lfHeight = -MulDiv(15, g_dpi, 72);
    tf.lfWeight = FW_SEMIBOLD;
    g_titleFont = CreateFontIndirectW(&tf);
    tf.lfHeight = -MulDiv(11, g_dpi, 72);
    g_headFont = CreateFontIndirectW(&tf);

    BuildControls();

    RECT rc{0, 0, S(860), S(724)};
    AdjustWindowRectExForDpi(&rc, style, FALSE, WS_EX_CONTROLPARENT, (UINT)g_dpi);
    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    SetWindowPos(g_wnd, nullptr, work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2,
                 w, h, SWP_NOZORDER);
    ShowWindow(g_wnd, SW_SHOWNORMAL);
    SetForegroundWindow(g_wnd);
    SetFocus(g_wnd);  // nothing selected at start (no field is "active" until you click it)
}
