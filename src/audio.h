#pragma once
#include "common.h"

#include <atomic>
#include <mutex>
#include <thread>

struct IMMDeviceEnumerator;
struct IAudioClient;
struct IAudioCaptureClient;
class DeviceWatcher;

// Records what your speakers/headphones play (WASAPI loopback), or with
// microphone=true the default recording device (your mic), into a RAM ring
// buffer of 48 kHz stereo 16-bit PCM. Pure Windows audio API, no game access.
class LoopbackAudio {
public:
    static constexpr int kRate = 48000;

    explicit LoopbackAudio(bool microphone = false);
    ~LoopbackAudio();

    void Start(int bufferSeconds);
    void Stop();

    // Copies audio between two QPC times (100 ns). Missing parts are silence.
    // Returns false if no audio has ever been captured.
    bool Extract(int64_t t0, int64_t t1, std::vector<int16_t>& out);

private:
    enum class Fmt { Unsupported, F32, S16, S24, S32 };

    void Thread();
    bool Open();
    void Close();
    void Process(const BYTE* data, UINT32 frames, DWORD flags, UINT64 qpc);
    void Write(const float* stereo, size_t frames, int64_t time);

    const bool m_mic;
    std::thread m_thread;
    HANDLE m_stop = nullptr;
    std::atomic<bool> m_deviceChanged{false};

    ComPtr<IMMDeviceEnumerator> m_enum;
    ComPtr<IAudioClient> m_client;
    ComPtr<IAudioCaptureClient> m_capture;
    DeviceWatcher* m_watcher = nullptr;

    Fmt m_fmt = Fmt::Unsupported;
    int m_channels = 0;
    int m_inRate = 0;
    int m_blockAlign = 0;

    // resampler state
    double m_resPos = 0.0;
    float m_prevL = 0.f, m_prevR = 0.f;
    std::vector<float> m_tmp, m_res;

    // ring buffer
    std::mutex m_lock;
    std::vector<int16_t> m_ring;
    int64_t m_capFrames = 0;
    int64_t m_head = 0;  // absolute frame index of next write
    int64_t m_base = 0;  // QPC time of frame 0
    bool m_started = false;
};
