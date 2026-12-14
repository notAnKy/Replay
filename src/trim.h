#pragma once
#include "common.h"

// Clip length in seconds (reads the MP4 header only).
HRESULT GetMp4Duration(const std::wstring& path, double& seconds);

// Copies [start, end] of an MP4 into a new file WITHOUT re-encoding (no quality loss, very fast).
// The start snaps back to the nearest keyframe (Replay puts one every second).
HRESULT TrimMp4(const std::wstring& src, const std::wstring& dst, double startSec, double endSec);

// Small modal window with Start/End sliders. Returns the new file's path, or empty if cancelled.
std::wstring ShowTrimDialog(HWND owner, const std::wstring& path, HFONT font, int dpi);
