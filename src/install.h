#pragma once
#include "common.h"

// Simple per-user install, no admin rights needed:
//   %LOCALAPPDATA%\Programs\Replay\Replay.exe + Start menu & desktop shortcuts
//   + an entry in Settings > Apps so it can be uninstalled like any other app.
//
// Call at startup. Returns true if this process should exit right away
// (it just installed/updated and started the installed copy, or it uninstalled).
bool HandleInstall(const wchar_t* cmdLine, bool firstRun);
