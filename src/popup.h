#pragma once
#include "common.h"

// A tiny "Clip saved" popup in the top-right corner of the main monitor.
// - Never takes focus (the game keeps keyboard/mouse), clicks pass through it.
// - Silent, shows for ~1.5 s then fades out quickly.
// - It's a normal window of our own process: nothing is drawn inside the game.
// - Zero cost while hidden; drawn once when shown.
void PopupInit(HICON dotIcon);
void PopupSetMonitor(HMONITOR monitor);  // show it on the monitor being recorded
void PopupShow(const std::wstring& title, const std::wstring& detail, bool error = false, UINT showMs = 1500);
