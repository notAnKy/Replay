#include "audio.h"

#include <audioclient.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cmath>

#pragma comment(lib, "avrt.lib")

// Notices when the default output (or input, for the mic) device changes,
// e.g. headphones plugged in, so we follow it.
class DeviceWatcher : public IMMNotificationClient {
public:
    DeviceWatcher(std::atomic<bool>* flag, EDataFlow flow) : m_flag(flag), m_flow(flow) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == m_flow && role == eConsole) *m_flag = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    LONG m_ref = 1;
    std::atomic<bool>* m_flag;
    EDataFlow m_flow;
};

LoopbackAudio::LoopbackAudio(bool microphone) : m_mic(microphone) {}
LoopbackAudio::~LoopbackAudio() { Stop(); }

void LoopbackAudio::Start(int bufferSeconds) {
    Stop();
    {
        std::lock_guard<std::mutex> l(m_lock);
        m_capFrames = (int64_t)bufferSeconds * kRate;
        m_ring.assign((size_t)m_capFrames * 2, 0);
        m_head = 0;
        m_base = 0;
        m_started = false;
    }
    m_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_thread = std::thread(&LoopbackAudio::Thread, this);
}

void LoopbackAudio::Stop() {
    if (m_stop) SetEvent(m_stop);
    if (m_thread.joinable()) m_thread.join();
    if (m_stop) {
        CloseHandle(m_stop);
        m_stop = nullptr;
    }
}

void LoopbackAudio::Thread() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&m_enum)))) {
        m_watcher = new DeviceWatcher(&m_deviceChanged, m_mic ? eCapture : eRender);
        m_enum->RegisterEndpointNotificationCallback(m_watcher);
    }

    while (m_enum && WaitForSingleObject(m_stop, 0) != WAIT_OBJECT_0) {
        m_deviceChanged = false;
        if (!Open()) {
            WaitForSingleObject(m_stop, 1000);
            continue;
        }
        // Windows keeps 200 ms of sound for us, so checking 20x per second is plenty.
        while (!m_deviceChanged && WaitForSingleObject(m_stop, 50) == WAIT_TIMEOUT) {
            UINT32 packet = 0;
            HRESULT hr = m_capture->GetNextPacketSize(&packet);
            while (SUCCEEDED(hr) && packet > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 devPos = 0, qpc = 0;
                hr = m_capture->GetBuffer(&data, &frames, &flags, &devPos, &qpc);
                if (FAILED(hr)) break;
                Process(data, frames, flags, qpc);
                m_capture->ReleaseBuffer(frames);
                hr = m_capture->GetNextPacketSize(&packet);
            }
            if (FAILED(hr)) {
                Log(L"%s capture error 0x%08X, reopening device", m_mic ? L"Mic" : L"Audio", (unsigned)hr);
                break;
            }
        }
        if (m_deviceChanged) Log(L"Default %s device changed, switching", m_mic ? L"mic" : L"audio");
        Close();
    }

    if (m_enum && m_watcher) m_enum->UnregisterEndpointNotificationCallback(m_watcher);
    if (m_watcher) {
        m_watcher->Release();
        m_watcher = nullptr;
    }
    m_enum.Reset();
    CoUninitialize();
}

bool LoopbackAudio::Open() {
    ComPtr<IMMDevice> device;
    HRESULT hr = m_enum->GetDefaultAudioEndpoint(m_mic ? eCapture : eRender, eConsole, &device);
    if (FAILED(hr)) {
        static bool logged[2] = {};
        if (!logged[m_mic]) Log(L"No default %s device (0x%08X)", m_mic ? L"mic" : L"audio", (unsigned)hr);
        logged[m_mic] = true;
        return false;
    }
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)m_client.ReleaseAndGetAddressOf());
    if (FAILED(hr)) return false;

    WAVEFORMATEX* wf = nullptr;
    if (FAILED(m_client->GetMixFormat(&wf))) return false;

    m_channels = wf->nChannels;
    m_inRate = (int)wf->nSamplesPerSec;
    m_blockAlign = wf->nBlockAlign;
    bool isFloat = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(wf);
        isFloat = ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    }
    if (isFloat && wf->wBitsPerSample == 32) m_fmt = Fmt::F32;
    else if (!isFloat && wf->wBitsPerSample == 16) m_fmt = Fmt::S16;
    else if (!isFloat && wf->wBitsPerSample == 24) m_fmt = Fmt::S24;
    else if (!isFloat && wf->wBitsPerSample == 32) m_fmt = Fmt::S32;
    else m_fmt = Fmt::Unsupported;

    // Mic: plain capture (Windows may ask for / block mic access in Privacy settings).
    hr = m_client->Initialize(AUDCLNT_SHAREMODE_SHARED, m_mic ? 0 : AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, wf, nullptr);
    Log(L"%s: %d Hz, %d ch, %d bit, float=%d -> 0x%08X", m_mic ? L"Mic" : L"Audio loopback", m_inRate, m_channels, wf->wBitsPerSample,
        isFloat ? 1 : 0, (unsigned)hr);
    CoTaskMemFree(wf);
    if (FAILED(hr)) return false;
    if (FAILED(m_client->GetService(IID_PPV_ARGS(&m_capture)))) return false;
    if (FAILED(m_client->Start())) return false;

    m_resPos = 0.0;
    m_prevL = m_prevR = 0.f;
    return true;
}

void LoopbackAudio::Close() {
    if (m_client) m_client->Stop();
    m_capture.Reset();
    m_client.Reset();
}

void LoopbackAudio::Process(const BYTE* data, UINT32 frames, DWORD flags, UINT64 qpc) {
    if (frames == 0) return;
    const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data || m_fmt == Fmt::Unsupported;

    // 1) convert to stereo float
    m_tmp.resize((size_t)frames * 2);
    for (UINT32 f = 0; f < frames; ++f) {
        float ch[8] = {};
        if (!silent) {
            const BYTE* p = data + (size_t)f * m_blockAlign;
            int n = std::min(m_channels, 8);
            for (int c = 0; c < n; ++c) {
                switch (m_fmt) {
                    case Fmt::F32: ch[c] = reinterpret_cast<const float*>(p)[c]; break;
                    case Fmt::S16: ch[c] = reinterpret_cast<const int16_t*>(p)[c] / 32768.f; break;
                    case Fmt::S32: ch[c] = reinterpret_cast<const int32_t*>(p)[c] / 2147483648.f; break;
                    case Fmt::S24: {
                        const BYTE* s = p + c * 3;
                        int32_t v = (int32_t)((uint32_t)s[0] << 8 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 24);
                        ch[c] = v / 2147483648.f;
                        break;
                    }
                    default: break;
                }
            }
        }
        float l, r;
        if (m_channels == 1) {
            l = r = ch[0];
        } else {
            l = ch[0];
            r = ch[1];
            // simple surround -> stereo downmix (FL FR FC LFE BL BR SL SR)
            if (m_channels >= 3) { l += 0.707f * ch[2]; r += 0.707f * ch[2]; }
            if (m_channels >= 6) { l += 0.707f * ch[4]; r += 0.707f * ch[5]; }
            if (m_channels >= 8) { l += 0.707f * ch[6]; r += 0.707f * ch[7]; }
        }
        m_tmp[(size_t)f * 2] = l;
        m_tmp[(size_t)f * 2 + 1] = r;
    }

    // 2) resample to 48 kHz (linear) if needed
    const float* out = m_tmp.data();
    size_t outFrames = frames;
    if (m_inRate != kRate && m_inRate > 0) {
        const double step = (double)m_inRate / kRate;
        m_res.clear();
        double pos = m_resPos;  // position relative to "previous" sample (index 0 = prev)
        auto at = [&](size_t i, int c) -> float { return i == 0 ? (c ? m_prevR : m_prevL) : m_tmp[(i - 1) * 2 + c]; };
        while (pos < (double)frames) {
            size_t i = (size_t)pos;
            float t = (float)(pos - (double)i);
            m_res.push_back(at(i, 0) * (1 - t) + at(i + 1, 0) * t);
            m_res.push_back(at(i, 1) * (1 - t) + at(i + 1, 1) * t);
            pos += step;
        }
        m_resPos = pos - (double)frames;
        m_prevL = m_tmp[((size_t)frames - 1) * 2];
        m_prevR = m_tmp[((size_t)frames - 1) * 2 + 1];
        out = m_res.data();
        outFrames = m_res.size() / 2;
    }

    const bool tsValid = !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && qpc != 0;
    Write(out, outFrames, tsValid ? (int64_t)qpc : -1);
}

void LoopbackAudio::Write(const float* s, size_t frames, int64_t time) {
    std::lock_guard<std::mutex> l(m_lock);
    if (m_capFrames <= 0) return;
    if (!m_started) {
        if (time < 0) return;
        m_base = time;
        m_head = 0;
        m_started = true;
    }
    auto put = [&](float L, float R) {
        size_t idx = (size_t)(m_head % m_capFrames) * 2;
        m_ring[idx] = (int16_t)std::lround(std::clamp(L, -1.f, 1.f) * 32767.f);
        m_ring[idx + 1] = (int16_t)std::lround(std::clamp(R, -1.f, 1.f) * 32767.f);
        ++m_head;
    };

    if (time >= 0) {
        // Keep audio locked to the same clock as video. Windows sends nothing
        // while no sound is playing, so fill those gaps with silence.
        const int64_t expected = (time - m_base) * kRate / kHnsPerSec;
        int64_t diff = expected - m_head;
        const int64_t tolerance = kRate / 50;  // 20 ms
        if (diff > tolerance) {
            if (diff > m_capFrames) {
                m_head = expected - m_capFrames;
                diff = m_capFrames;
            }
            for (int64_t k = 0; k < diff; ++k) put(0.f, 0.f);
        } else if (diff < -tolerance) {
            size_t drop = (size_t)std::min<int64_t>(-diff, (int64_t)frames);
            s += drop * 2;
            frames -= drop;
        }
    }
    for (size_t k = 0; k < frames; ++k) put(s[k * 2], s[k * 2 + 1]);
}

bool LoopbackAudio::Extract(int64_t t0, int64_t t1, std::vector<int16_t>& out) {
    std::lock_guard<std::mutex> l(m_lock);
    if (!m_started) {
        // Nothing has played yet: still give the clip a (silent) audio track.
        if (t1 <= t0) return false;
        out.assign((size_t)((t1 - t0) * kRate / kHnsPerSec) * 2, 0);
        return true;
    }
    const int64_t f0 = (t0 - m_base) * kRate / kHnsPerSec;
    const int64_t f1 = (t1 - m_base) * kRate / kHnsPerSec;
    if (f1 <= f0) return false;
    out.assign((size_t)(f1 - f0) * 2, 0);
    const int64_t lo = std::max<int64_t>(std::max<int64_t>(0, m_head - m_capFrames), f0);
    const int64_t hi = std::min(m_head, f1);
    for (int64_t f = lo; f < hi; ++f) {
        size_t src = (size_t)(f % m_capFrames) * 2;
        size_t dst = (size_t)(f - f0) * 2;
        out[dst] = m_ring[src];
        out[dst + 1] = m_ring[src + 1];
    }
    return true;
}
