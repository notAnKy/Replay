#pragma once
#include "common.h"

// Name of the game (or app) in front right now, e.g. L"Fortnite", for clip file names.
// Ban-safe: it only asks Windows which window is in front and reads the program list
// (the same list Task Manager shows). It never opens, reads or touches the game's process.
// Returns L"" if nothing useful is in front.
std::wstring DetectGameName();
