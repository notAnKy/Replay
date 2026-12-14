#pragma once
#include "common.h"
#include "settings.h"

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct IMFDXGIDeviceManager;
struct IMFActivate;
struct IMFTransform;
struct IMFVideoSampleAllocatorEx;
struct ICodecAPI;
class ScreenCapture;
class LoopbackAudio;
class VideoConverter;
class NvencEncoder;

// Keeps the last N seconds of gameplay in RAM, already compressed by the GPU's
// video encoder chip (NVENC / Quick Sync / AMF). Saving just writes that
// memory to an MP4, so it is instant and nothing is re-encoded.
class Recorder {
public:
    Recorder();
    ~Recorder();

    bool Start(const Settings& s, HWND notify, std::wstring& error);
    void Stop();
    bool Running() const { return m_running; }

    // Saves the replay buffer in the background. Posts WM_APP_CLIP_SAVED to
    // `notify` when done. Returns false if a save is already in progress.
    // name: game name for the file (e.g. L"Fortnite"), empty = "Replay".
    bool SaveClip(HWND notify, int seconds, const std::wstring& name = L"");
    void WaitForSave(DWORD timeoutMs);

    std::wstring Description() const;
    // Set when the chosen video format couldn't be used (e.g. AV1 on an RTX 30): explains the fallback.
    std::wstring CodecNote() const { return m_codecNote; }

private:
    HRESULT ConfigureEncoder();
    HRESULT CreateSampleAllocator();
    void EncodeLoop();
    bool FeedFrame();  // false = stop requested
    bool WaitNextTick(int64_t& t);
    void NvencLoop();
    void ShutdownMft();
    void DrainOutput();
    void StorePacket(std::shared_ptr<VideoPacket> p);

    Settings m_s;
    HWND m_notify = nullptr;

    ComPtr<ID3D11Device> m_dev;
    ComPtr<ID3D11DeviceContext> m_ctx;
    ComPtr<IMFDXGIDeviceManager> m_devMgr;
    UINT m_resetToken = 0;
    ComPtr<IMFActivate> m_encAct;
    ComPtr<IMFTransform> m_mft;
    ComPtr<ICodecAPI> m_codec;
    ComPtr<IMFVideoSampleAllocatorEx> m_alloc;
    DWORD m_inId = 0, m_outId = 0;

    std::unique_ptr<ScreenCapture> m_cap;
    std::unique_ptr<VideoConverter> m_conv;
    std::unique_ptr<LoopbackAudio> m_audio;
    std::unique_ptr<LoopbackAudio> m_mic;  // only when "Record my mic" is on
    std::unique_ptr<NvencEncoder> m_nvenc;
    bool m_isNvidia = false;
    bool m_nvencArgb = false;  // NVENC reads the screen texture directly (no conversion step)
    Codec m_videoCodec = Codec::H264;  // video format actually in use
    UINT m_bitrate = 0;           // bits/s actually in use
    std::wstring m_codecNote;
    UINT BitrateFor(Codec c) const { return (UINT)(m_s.bitrateMbps * 1000000.0 * CodecBitrateFactor(c)); }

    std::thread m_encThread;
    HANDLE m_stopEvent = nullptr;
    HANDLE m_timer = nullptr;

    UINT m_w = 0, m_h = 0, m_fps = 60;
    int64_t m_frameDur = 0, m_startTime = 0, m_lastIdx = -1, m_lastKeyTime = 0;
    int m_errors = 0;
    bool m_restartPosted = false;
    std::wstring m_gpuName, m_encName;

    std::mutex m_pktLock;
    std::deque<PacketPtr> m_pkts;
    std::vector<uint8_t> m_seqHeader;
    uint64_t m_packetCount = 0;

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_saving{false};
};

std::vector<std::wstring> ListGpus();
