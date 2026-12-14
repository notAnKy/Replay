#pragma once
#include "common.h"

#include <functional>

struct ID3D11Device;
struct ID3D11Texture2D;

// Captures a whole monitor with Windows.Graphics.Capture (the same API used by
// OBS, Discord and the Xbox Game Bar). It never opens, reads or injects into
// any game process: it only receives the finished desktop image from Windows.
class ScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture();

    HRESULT Start(ID3D11Device* device, HMONITOR monitor, bool captureCursor, UINT fps, UINT& width, UINT& height);
    void Stop();

    // Runs fn with the most recent frame (GPU texture, BGRA) while the frame is locked.
    // Returns false if no frame has arrived yet.
    bool WithLatest(const std::function<void(ID3D11Texture2D*)>& fn);

private:
    struct Impl;
    std::unique_ptr<Impl> m_;
};
