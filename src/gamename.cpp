#include "gamename.h"

#include <tlhelp32.h>

#include <algorithm>
#include <cwctype>

namespace {

// Popular games whose .exe names aren't pretty.
struct Known {
    const wchar_t* exe;
    const wchar_t* name;
};
const Known kKnown[] = {
    {L"fortniteclient-win64-shipping.exe", L"Fortnite"},
    {L"valorant-win64-shipping.exe", L"Valorant"},
    {L"cs2.exe", L"CS2"},
    {L"csgo.exe", L"CSGO"},
    {L"r5apex.exe", L"Apex Legends"},
    {L"r5apex_dx12.exe", L"Apex Legends"},
    {L"league of legends.exe", L"League of Legends"},
    {L"overwatch.exe", L"Overwatch"},
    {L"rocketleague.exe", L"Rocket League"},
    {L"marvel-win64-shipping.exe", L"Marvel Rivals"},
    {L"cod.exe", L"Call of Duty"},
    {L"blackops6.exe", L"Call of Duty"},
    {L"rainbowsix.exe", L"Rainbow Six Siege"},
    {L"rainbowsix_vulkan.exe", L"Rainbow Six Siege"},
    {L"robloxplayerbeta.exe", L"Roblox"},
    {L"minecraft.windows.exe", L"Minecraft"},
    {L"javaw.exe", L"Minecraft"},
    {L"gta5.exe", L"GTA V"},
    {L"gta5_enhanced.exe", L"GTA V"},
    {L"dota2.exe", L"Dota 2"},
    {L"tslgame.exe", L"PUBG"},
    {L"eldenring.exe", L"Elden Ring"},
    {L"destiny2.exe", L"Destiny 2"},
    {L"rustclient.exe", L"Rust"},
    {L"deadlock.exe", L"Deadlock"},
    {L"project8.exe", L"Deadlock"},
    {L"thefinals.exe", L"The Finals"},
    {L"discovery.exe", L"The Finals"},
    {L"rdr2.exe", L"Red Dead Redemption 2"},
    {L"cyberpunk2077.exe", L"Cyberpunk 2077"},
    {L"fc25.exe", L"EA FC"},
    {L"fc26.exe", L"EA FC"},
};

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

// The program's .exe name from Windows' process list (no handle to the process is opened).
std::wstring ExeNameOf(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return L"";
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    std::wstring name;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == pid) {
            name = pe.szExeFile;
            break;
        }
    }
    CloseHandle(snap);
    return name;
}

// Keep it a safe, short file name: letters, digits, spaces, - and +.
std::wstring Clean(const std::wstring& in) {
    std::wstring out;
    bool space = false;
    for (wchar_t c : in) {
        const bool ok = iswalnum(c) || c == L'-' || c == L'+' || c == L'\'' ;
        if (ok) {
            if (space && !out.empty()) out += L' ';
            out += c;
            space = false;
        } else {
            space = true;
        }
        if (out.size() >= 40) break;
    }
    return out;
}

bool CoversMonitor(HWND w) {
    RECT r{};
    if (!GetWindowRect(w, &r)) return false;
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right &&
           r.bottom >= mi.rcMonitor.bottom;
}

}  // namespace

std::wstring DetectGameName() {
    HWND fg = GetForegroundWindow();
    if (!fg) return L"";
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid || pid == GetCurrentProcessId()) return L"";

    const std::wstring exe = ExeNameOf(pid);
    const std::wstring lexe = Lower(exe);
    for (const auto& k : kKnown)
        if (lexe == k.exe) return k.name;
    if (lexe == L"explorer.exe" || lexe.empty()) return L"Desktop";

    // Unknown full-screen game: its window title is usually the game's name.
    if (CoversMonitor(fg)) {
        wchar_t title[128] = {};
        GetWindowTextW(fg, title, 128);
        std::wstring t = Clean(title);
        if (!t.empty()) return t;
    }
    // Otherwise the program name without ".exe" and engine suffixes.
    std::wstring stem = exe.substr(0, exe.size() > 4 ? exe.size() - 4 : exe.size());
    for (const wchar_t* suffix : {L"-Win64-Shipping", L"-WinGDK-Shipping", L"_x64", L"64", L"_dx12", L"_dx11"}) {
        const size_t n = wcslen(suffix);
        if (stem.size() > n && _wcsicmp(stem.c_str() + stem.size() - n, suffix) == 0) stem.resize(stem.size() - n);
    }
    return Clean(stem);
}
