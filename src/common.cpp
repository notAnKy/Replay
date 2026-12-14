#include "common.h"

#include <shlobj.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <share.h>

namespace {
std::mutex g_logMutex;
FILE* g_log = nullptr;
}  // namespace

void LogInit(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_log) return;
    g_log = _wfsopen(path.c_str(), L"w, ccs=UTF-8", _SH_DENYWR);  // others may read it while we run
}

void Log(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    std::lock_guard<std::mutex> lock(g_logMutex);
#ifdef _DEBUG
    wchar_t dbg[2100];
    swprintf_s(dbg, L"[Replay] %s\n", buf);
    OutputDebugStringW(dbg);
#endif
    if (!g_log) return;
    fwprintf(g_log, L"[%02d:%02d:%02d.%03d] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
    fflush(g_log);
}

int64_t NowHns() {
    static const int64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (c.QuadPart / freq) * kHnsPerSec + (c.QuadPart % freq) * kHnsPerSec / freq;
}

std::wstring AppDataDir() {
    std::wstring dir;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) {
        dir = p;
        CoTaskMemFree(p);
    } else {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        dir = tmp;
    }
    dir += L"\\Replay";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}
