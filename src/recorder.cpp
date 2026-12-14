#include "recorder.h"

#include "audio.h"
#include "capture.h"
#include "muxer.h"
#include "nvenc.h"

#include <avrt.h>
#include <codecapi.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <shlobj.h>
#include <strmif.h>

#include <algorithm>
#include <map>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "avrt.lib")

// ---------------------------------------------------------------------------
// GPU colour conversion + scaling: BGRA screen image -> NV12 at output size.
// Runs entirely on the GPU's video engine via D3D11 VideoProcessor.
// ---------------------------------------------------------------------------
class VideoConverter {
public:
    HRESULT Init(ID3D11Device* dev, ID3D11DeviceContext* ctx, UINT outW, UINT outH, UINT fps) {
        HR_CHECK(dev->QueryInterface(IID_PPV_ARGS(&m_vdev)));
        HR_CHECK(ctx->QueryInterface(IID_PPV_ARGS(&m_vctx)));
        m_dev = dev;
        m_ctx = ctx;
        m_outW = outW;
        m_outH = outH;
        m_fps = fps;
        return S_OK;
    }

    HRESULT Convert(ID3D11Texture2D* in, ID3D11Texture2D* out, UINT outSlice) {
        D3D11_TEXTURE2D_DESC d{};
        in->GetDesc(&d);
        if (!m_vp || d.Width != m_inW || d.Height != m_inH) HR_CHECK(Setup(d.Width, d.Height));

        ID3D11VideoProcessorInputView* inView = nullptr;
        if (!m_copyInput) {
            // Read the captured frame directly (no copy). Windows rotates a few frame buffers, so cache their views.
            auto iv = m_inViews.find(in);
            if (iv == m_inViews.end()) {
                if (m_inViews.size() > 8) m_inViews.clear();
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
                ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                ComPtr<ID3D11VideoProcessorInputView> view;
                HRESULT hr = m_vdev->CreateVideoProcessorInputView(in, m_enum.Get(), &ivd, &view);
                if (SUCCEEDED(hr)) {
                    iv = m_inViews.emplace(in, view).first;
                } else {
                    Log(L"Driver can't read capture frames directly (0x%08X); using a copy instead", (unsigned)hr);
                    m_copyInput = true;
                    m_inViews.clear();
                }
            }
            if (!m_copyInput) inView = iv->second.Get();
        }
        if (m_copyInput) {
            if (!m_copyTex) {
                D3D11_TEXTURE2D_DESC cd = d;
                cd.MipLevels = 1;
                cd.ArraySize = 1;
                cd.Usage = D3D11_USAGE_DEFAULT;
                cd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                cd.CPUAccessFlags = 0;
                cd.MiscFlags = 0;
                HR_CHECK(m_dev->CreateTexture2D(&cd, nullptr, &m_copyTex));
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
                ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                HR_CHECK(m_vdev->CreateVideoProcessorInputView(m_copyTex.Get(), m_enum.Get(), &ivd, &m_copyView));
            }
            m_ctx->CopyResource(m_copyTex.Get(), in);
            inView = m_copyView.Get();
        }

        auto key = std::make_pair(out, outSlice);
        auto it = m_outViews.find(key);
        if (it == m_outViews.end()) {
            D3D11_TEXTURE2D_DESC od{};
            out->GetDesc(&od);
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
            if (od.ArraySize > 1) {
                ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
                ov.Texture2DArray.FirstArraySlice = outSlice;
                ov.Texture2DArray.ArraySize = 1;
            } else {
                ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            }
            ComPtr<ID3D11VideoProcessorOutputView> view;
            HR_CHECK(m_vdev->CreateVideoProcessorOutputView(out, m_enum.Get(), &ov, &view));
            it = m_outViews.emplace(key, view).first;
        }

        D3D11_VIDEO_PROCESSOR_STREAM st{};
        st.Enable = TRUE;
        st.pInputSurface = inView;
        return m_vctx->VideoProcessorBlt(m_vp.Get(), it->second.Get(), 0, 1, &st);
    }

private:
    HRESULT Setup(UINT inW, UINT inH) {
        m_vp.Reset();
        m_enum.Reset();
        m_inViews.clear();
        m_copyView.Reset();
        m_copyTex.Reset();
        m_outViews.clear();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputFrameRate = {m_fps, 1};
        cd.InputWidth = inW;
        cd.InputHeight = inH;
        cd.OutputFrameRate = {m_fps, 1};
        cd.OutputWidth = m_outW;
        cd.OutputHeight = m_outH;
        cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        HR_CHECK(m_vdev->CreateVideoProcessorEnumerator(&cd, &m_enum));
        HR_CHECK(m_vdev->CreateVideoProcessor(m_enum.Get(), 0, &m_vp));

        ComPtr<ID3D11VideoContext1> v1;
        if (SUCCEEDED(m_vctx.As(&v1))) {
            v1->VideoProcessorSetStreamColorSpace1(m_vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            v1->VideoProcessorSetOutputColorSpace1(m_vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};
            inCs.RGB_Range = 0;  // full
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
            outCs.YCbCr_Matrix = 1;  // BT.709
            outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            m_vctx->VideoProcessorSetStreamColorSpace(m_vp.Get(), 0, &inCs);
            m_vctx->VideoProcessorSetOutputColorSpace(m_vp.Get(), &outCs);
        }

        RECT src{0, 0, (LONG)inW, (LONG)inH};
        RECT dst{0, 0, (LONG)m_outW, (LONG)m_outH};
        m_vctx->VideoProcessorSetStreamFrameFormat(m_vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        m_vctx->VideoProcessorSetStreamSourceRect(m_vp.Get(), 0, TRUE, &src);
        m_vctx->VideoProcessorSetStreamDestRect(m_vp.Get(), 0, TRUE, &dst);
        m_vctx->VideoProcessorSetOutputTargetRect(m_vp.Get(), TRUE, &dst);
        m_vctx->VideoProcessorSetStreamAutoProcessingMode(m_vp.Get(), 0, FALSE);
        m_inW = inW;
        m_inH = inH;
        Log(L"Video converter: %ux%u -> %ux%u NV12", inW, inH, m_outW, m_outH);
        return S_OK;
    }

    ComPtr<ID3D11VideoDevice> m_vdev;
    ComPtr<ID3D11VideoContext> m_vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> m_enum;
    ComPtr<ID3D11VideoProcessor> m_vp;
    ComPtr<ID3D11Device> m_dev;
    ComPtr<ID3D11DeviceContext> m_ctx;
    std::map<ID3D11Texture2D*, ComPtr<ID3D11VideoProcessorInputView>> m_inViews;
    bool m_copyInput = false;  // fallback if the driver can't read capture frames directly
    ComPtr<ID3D11Texture2D> m_copyTex;
    ComPtr<ID3D11VideoProcessorInputView> m_copyView;
    std::map<std::pair<ID3D11Texture2D*, UINT>, ComPtr<ID3D11VideoProcessorOutputView>> m_outViews;
    UINT m_inW = 0, m_inH = 0, m_outW = 0, m_outH = 0, m_fps = 60;
};

namespace {

// Hardware encoders are asynchronous: they tell us when they want a frame and
// when a compressed frame is ready. This pumps those events to our thread.
class EventPump : public IMFAsyncCallback {
public:
    explicit EventPump(IMFMediaEventGenerator* gen) : m_gen(gen) { m_ready = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
    ~EventPump() { CloseHandle(m_ready); }

    HANDLE Ready() const { return m_ready; }
    HRESULT Request() { return m_gen->BeginGetEvent(this, nullptr); }
    bool Take(ComPtr<IMFMediaEvent>& ev) {
        std::lock_guard<std::mutex> l(m_lock);
        if (!m_event) return false;
        ev = std::move(m_event);
        return true;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* result) override {
        ComPtr<IMFMediaEvent> ev;
        HRESULT hr = m_gen->EndGetEvent(result, &ev);
        {
            std::lock_guard<std::mutex> l(m_lock);
            if (SUCCEEDED(hr)) m_event = ev;
        }
        SetEvent(m_ready);
        return S_OK;
    }

private:
    LONG m_ref = 1;
    ComPtr<IMFMediaEventGenerator> m_gen;
    HANDLE m_ready = nullptr;
    std::mutex m_lock;
    ComPtr<IMFMediaEvent> m_event;
};

struct GpuInfo {
    ComPtr<IDXGIAdapter1> adapter;
    std::wstring name;
    LUID luid{};
    UINT vendor = 0;
};

std::vector<GpuInfo> EnumGpus() {
    std::vector<GpuInfo> out;
    ComPtr<IDXGIFactory6> f;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)))) return out;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (FAILED(f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)))) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        out.push_back({a, d.Description, d.AdapterLuid, d.VendorId});
    }
    return out;
}

HRESULT FindHwEncoder(const LUID& luid, ComPtr<IMFActivate>& act, ComPtr<IMFTransform>& mft, std::wstring& name) {
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO out{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    HR_CHECK(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &in, &out,
                       &acts, &n));
    HRESULT result = MF_E_TOPO_CODEC_NOT_FOUND;
    for (UINT32 i = 0; i < n; ++i) {
        if (!mft) {
            LUID l{};
            UINT32 sz = 0;
            bool hasLuid = SUCCEEDED(acts[i]->GetBlob(MFT_ENUM_ADAPTER_LUID, (UINT8*)&l, sizeof(l), &sz));
            bool match = !hasLuid || (l.LowPart == luid.LowPart && l.HighPart == luid.HighPart);
            if (match && SUCCEEDED(acts[i]->ActivateObject(IID_PPV_ARGS(&mft)))) {
                act = acts[i];
                wchar_t* fn = nullptr;
                UINT32 len = 0;
                if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fn, &len))) {
                    name = fn;
                    CoTaskMemFree(fn);
                }
                result = S_OK;
            }
        }
        acts[i]->Release();
    }
    CoTaskMemFree(acts);
    return result;
}

void SetCodecU32(ICodecAPI* c, const GUID& key, UINT32 v) {
    VARIANT var;
    VariantInit(&var);
    var.vt = VT_UI4;
    var.ulVal = v;
    c->SetValue(&key, &var);
}

void SetCodecBool(ICodecAPI* c, const GUID& key, bool v) {
    VARIANT var;
    VariantInit(&var);
    var.vt = VT_BOOL;
    var.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
    c->SetValue(&key, &var);
}

// "Fortnite_2026-12-13_21-30-05.mp4" (or "Replay_..." when no game name).
std::wstring TimestampedName(const std::wstring& prefix) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t buf[64];
    swprintf_s(buf, L"_%04d-%02d-%02d_%02d-%02d-%02d.mp4", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
               st.wSecond);
    return (prefix.empty() ? std::wstring(L"Replay") : prefix) + buf;
}

}  // namespace

std::vector<std::wstring> ListGpus() {
    std::vector<std::wstring> names;
    for (auto& g : EnumGpus()) names.push_back(g.name);
    return names;
}

Recorder::Recorder() = default;
Recorder::~Recorder() { Stop(); }

std::wstring Recorder::Description() const {
    if (!m_running) return L"not recording";
    wchar_t b[256];
    swprintf_s(b, L"%ux%u @ %u FPS, %s, last %ds", m_w, m_h, m_fps, CodecName(m_videoCodec), m_s.clipSeconds);
    return b;
}

bool Recorder::Start(const Settings& s, HWND notify, std::wstring& err) {
    Stop();
    m_s = s;
    m_notify = notify;
    m_restartPosted = false;
    m_codecNote.clear();

    auto gpus = EnumGpus();
    if (gpus.empty()) {
        err = L"No graphics card found.";
        return false;
    }
    if (!s.gpuName.empty())
        std::stable_partition(gpus.begin(), gpus.end(), [&](const GpuInfo& g) { return g.name == s.gpuName; });

    for (auto& g : gpus) {
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        HRESULT hr = D3D11CreateDevice(g.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 2,
                                       D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (FAILED(hr)) {
            Log(L"D3D11 device on %s failed: 0x%08X", g.name.c_str(), (unsigned)hr);
            continue;
        }
        ComPtr<IMFActivate> act;
        ComPtr<IMFTransform> mft;
        std::wstring encName;
        if (FAILED(FindHwEncoder(g.luid, act, mft, encName))) {
            Log(L"No hardware H.264 encoder on %s", g.name.c_str());
            continue;
        }
        m_dev = dev;
        m_ctx = ctx;
        m_encAct = act;
        m_mft = mft;
        m_gpuName = g.name;
        m_encName = encName;
        m_isNvidia = g.vendor == 0x10DE;
        break;
    }
    if (!m_mft) {
        err = L"No hardware video encoder found. Update your graphics drivers.";
        return false;
    }
    Log(L"Using GPU: %s, encoder: %s", m_gpuName.c_str(), m_encName.c_str());

    auto fail = [&](const wchar_t* what, HRESULT hr) {
        wchar_t b[300];
        swprintf_s(b, L"%s (error 0x%08X). Details in %%APPDATA%%\\Replay\\replay.log", what, (unsigned)hr);
        err = b;
        Log(L"%s", b);
        Stop();
        return false;
    };

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
    // Note: we deliberately do NOT raise our GPU priority. The game always goes first.

    HRESULT hr = MFCreateDXGIDeviceManager(&m_resetToken, &m_devMgr);
    if (FAILED(hr)) return fail(L"Media Foundation device manager failed", hr);
    hr = m_devMgr->ResetDevice(m_dev.Get(), m_resetToken);
    if (FAILED(hr)) return fail(L"Media Foundation device manager failed", hr);

    // Screen capture (primary monitor)
    m_cap = std::make_unique<ScreenCapture>();
    UINT capW = 0, capH = 0;
    HMONITOR mon = FindMonitor(s.monitor);
    hr = m_cap->Start(m_dev.Get(), mon, s.captureCursor, (UINT)s.fps, capW, capH);
    if (FAILED(hr) || capW == 0 || capH == 0) return fail(L"Screen capture failed to start", hr);

    UINT outH = capH;
    if (s.outputHeight > 0 && (UINT)s.outputHeight < capH) outH = (UINT)s.outputHeight;
    UINT outW = (UINT)((uint64_t)capW * outH / capH);
    m_w = outW & ~1u;
    m_h = outH & ~1u;
    m_fps = (UINT)s.fps;
    m_frameDur = kHnsPerSec / m_fps;

    // NVIDIA: talk to NVENC directly (least CPU). Otherwise, or if that fails: Windows Media Foundation.
    if (m_isNvidia) {
        // At native resolution NVENC can read the screen texture itself and do the colour
        // conversion inside the encoder chip: no conversion step of ours at all.
        wchar_t force[8] = {};
        const bool forceNv12 = GetEnvironmentVariableW(L"REPLAY_FORCE_NV12", force, 8) > 0;  // for testing
        const bool argb = !forceNv12 && m_w == capW && m_h == capH;
        auto nv = std::make_unique<NvencEncoder>();
        bool unsupported = false;
        Codec codec = s.codec;
        bool ok = nv->Open(m_dev.Get(), m_w, m_h, m_fps, BitrateFor(codec), argb, codec, &unsupported);
        if (!ok && unsupported && codec != Codec::H264) {
            m_codecNote = std::wstring(CodecName(codec)) + L" isn't supported by this graphics card, so clips use H.264.";
            codec = Codec::H264;
            ok = nv->Open(m_dev.Get(), m_w, m_h, m_fps, BitrateFor(codec), argb, codec);
        }
        if (ok) {
            m_nvenc = std::move(nv);
            m_nvencArgb = argb;
            m_videoCodec = codec;
            m_bitrate = BitrateFor(codec);
            {
                std::lock_guard<std::mutex> l(m_pktLock);
                m_seqHeader = m_nvenc->SequenceHeader();
            }
            ShutdownMft();  // not needed
            m_encName = L"NVENC (direct)";
        } else {
            Log(L"Direct NVENC unavailable, using the Media Foundation encoder instead");
        }
    }
    if (!m_nvenc) {
        // Media Foundation path (AMD / Intel GPUs): H.264 for now.
        if (s.codec != Codec::H264 && m_codecNote.empty())
            m_codecNote = std::wstring(CodecName(s.codec)) + L" is only available on NVIDIA graphics for now, so clips use H.264.";
        m_videoCodec = Codec::H264;
        m_bitrate = BitrateFor(Codec::H264);
        hr = ConfigureEncoder();
        if (FAILED(hr)) return fail(L"Video encoder setup failed", hr);
        hr = CreateSampleAllocator();
        if (FAILED(hr)) return fail(L"GPU frame buffers could not be created", hr);
    }

    m_conv = std::make_unique<VideoConverter>();
    hr = m_conv->Init(m_dev.Get(), m_ctx.Get(), m_w, m_h, m_fps);
    if (FAILED(hr)) return fail(L"GPU video converter failed", hr);

    if (s.recordAudio) {
        m_audio = std::make_unique<LoopbackAudio>();
        m_audio->Start(s.BufferSeconds() + 10);
    }
    if (s.recordMic) {
        m_mic = std::make_unique<LoopbackAudio>(true);
        m_mic->Start(s.BufferSeconds() + 10);
    }

    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!m_timer) m_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    m_startTime = NowHns();
    m_lastIdx = -1;
    m_lastKeyTime = m_startTime;
    m_errors = 0;
    m_packetCount = 0;
    m_running = true;
    m_encThread = std::thread(&Recorder::EncodeLoop, this);
    Log(L"Recording: %ux%u @ %u fps, %s %u kbps, buffer %d s, audio %d, mic %d", m_w, m_h, m_fps, CodecName(m_videoCodec), m_bitrate / 1000,
        s.BufferSeconds(), s.recordAudio ? 1 : 0, s.recordMic ? 1 : 0);
    return true;
}

HRESULT Recorder::ConfigureEncoder() {
    ComPtr<IMFAttributes> attrs;
    HR_CHECK(m_mft->GetAttributes(&attrs));
    if (!MFGetAttributeUINT32(attrs.Get(), MF_TRANSFORM_ASYNC, FALSE)) {
        Log(L"Encoder is not asynchronous; unsupported");
        return E_NOTIMPL;
    }
    HR_CHECK(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);

    HR_CHECK(m_mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(m_devMgr.Get())));

    if (FAILED(m_mft->GetStreamIDs(1, &m_inId, 1, &m_outId))) m_inId = m_outId = 0;

    const UINT32 bitrate = m_bitrate;
    auto applyCodecSettings = [&] {
        if (!m_codec) return;
        SetCodecU32(m_codec.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        SetCodecU32(m_codec.Get(), CODECAPI_AVEncCommonMeanBitRate, bitrate);
        SetCodecU32(m_codec.Get(), CODECAPI_AVEncMPVGOPSize, m_fps);  // keyframe every second
        SetCodecU32(m_codec.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        SetCodecBool(m_codec.Get(), CODECAPI_AVLowLatencyMode, true);
    };
    m_mft.As(&m_codec);
    applyCodecSettings();

    ComPtr<IMFMediaType> out;
    HR_CHECK(MFCreateMediaType(&out));
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    out->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, m_w, m_h);
    MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, m_fps, 1);
    MFSetAttributeRatio(out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    out->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    out->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    out->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    out->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    HR_CHECK(m_mft->SetOutputType(m_outId, out.Get(), 0));

    ComPtr<IMFMediaType> in;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> t;
        if (FAILED(m_mft->GetInputAvailableType(m_inId, i, &t))) break;
        GUID sub{};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub == MFVideoFormat_NV12) {
            in = t;
            break;
        }
    }
    if (!in) {
        HR_CHECK(MFCreateMediaType(&in));
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    }
    MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, m_w, m_h);
    MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, m_fps, 1);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    HR_CHECK(m_mft->SetInputType(m_inId, in.Get(), 0));

    applyCodecSettings();  // some drivers only accept these after the types are set

    HR_CHECK(m_mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0));
    HR_CHECK(m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    HR_CHECK(m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    return S_OK;
}

HRESULT Recorder::CreateSampleAllocator() {
    ComPtr<IMFMediaType> t;
    HR_CHECK(MFCreateMediaType(&t));
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, m_w, m_h);
    MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, m_fps, 1);
    t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    const UINT32 flagSets[] = {D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER, D3D11_BIND_RENDER_TARGET};
    HRESULT hr = E_FAIL;
    for (UINT32 flags : flagSets) {
        m_alloc.Reset();
        HR_CHECK(MFCreateVideoSampleAllocatorEx(IID_PPV_ARGS(&m_alloc)));
        HR_CHECK(m_alloc->SetDirectXManager(m_devMgr.Get()));
        ComPtr<IMFAttributes> a;
        HR_CHECK(MFCreateAttributes(&a, 2));
        a->SetUINT32(MF_SA_D3D11_BINDFLAGS, flags);
        a->SetUINT32(MF_SA_D3D11_USAGE, D3D11_USAGE_DEFAULT);
        hr = m_alloc->InitializeSampleAllocatorEx(4, 12, a.Get(), t.Get());
        if (SUCCEEDED(hr)) return S_OK;
        Log(L"Sample allocator with bind flags 0x%X failed: 0x%08X", flags, (unsigned)hr);
    }
    return hr;
}

void Recorder::Stop() {
    if (m_stopEvent) SetEvent(m_stopEvent);
    if (m_encThread.joinable()) m_encThread.join();

    if (m_audio) {
        m_audio->Stop();
        m_audio.reset();
    }
    if (m_mic) {
        m_mic->Stop();
        m_mic.reset();
    }
    if (m_cap) {
        m_cap->Stop();
        m_cap.reset();
    }
    m_conv.reset();
    m_nvenc.reset();
    ShutdownMft();
    if (m_alloc) m_alloc->UninitializeSampleAllocator();
    m_alloc.Reset();
    m_devMgr.Reset();
    m_ctx.Reset();
    m_dev.Reset();

    if (m_stopEvent) CloseHandle(m_stopEvent);
    if (m_timer) CloseHandle(m_timer);
    m_stopEvent = m_timer = nullptr;
    {
        std::lock_guard<std::mutex> l(m_pktLock);
        m_pkts.clear();
        m_seqHeader.clear();
    }
    if (m_running) Log(L"Recording stopped");
    m_running = false;
}

void Recorder::ShutdownMft() {
    if (m_mft) {
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        ComPtr<IMFShutdown> sd;
        if (SUCCEEDED(m_mft.As(&sd))) sd->Shutdown();
    }
    m_codec.Reset();
    m_mft.Reset();
    if (m_encAct) m_encAct->ShutdownObject();
    m_encAct.Reset();
}

bool Recorder::WaitNextTick(int64_t& t) {
    // Wait until the next frame slot (steady 30/60 FPS no matter what the game does).
    HANDLE waits[2] = {m_stopEvent, m_timer};
    const int64_t target = m_startTime + (m_lastIdx + 1) * m_frameDur;
    const int64_t now = NowHns();
    if (target > now) {
        LARGE_INTEGER due;
        due.QuadPart = -(target - now);
        SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE);
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) return false;
    } else if (WaitForSingleObject(m_stopEvent, 0) == WAIT_OBJECT_0) {
        return false;
    }
    int64_t idx = (NowHns() - m_startTime) / m_frameDur;
    if (idx <= m_lastIdx) idx = m_lastIdx + 1;
    m_lastIdx = idx;
    t = m_startTime + idx * m_frameDur;
    return true;
}

void Recorder::NvencLoop() {
    int slot = 0;
    int64_t t = 0;
    while (WaitNextTick(t)) {
        auto p = std::make_shared<VideoPacket>();
        HRESULT hr = E_FAIL, encHr = E_FAIL;
        bool haveFrame;
        if (m_nvencArgb) {
            // Encode straight from the captured frame (held locked until NVENC has read it).
            haveFrame = m_cap->WithLatest([&](ID3D11Texture2D* src) {
                hr = S_OK;
                encHr = m_nvenc->EncodeTexture(src, slot, t, m_frameDur, *p);
            });
        } else {
            ID3D11Texture2D* tex = m_nvenc->InputTexture(slot);
            haveFrame = m_cap->WithLatest([&](ID3D11Texture2D* src) { hr = m_conv->Convert(src, tex, 0); });
            if (haveFrame && SUCCEEDED(hr)) encHr = m_nvenc->Encode(slot, t, m_frameDur, *p);
        }
        if (!haveFrame) continue;  // capture hasn't delivered the first frame yet
        if (FAILED(hr)) {
            if (m_errors++ < 5) Log(L"GPU convert failed: 0x%08X", (unsigned)hr);
        } else {
            if (SUCCEEDED(encHr) && !p->data.empty()) {
                if (!p->key) p->key = IsKeyframe(m_videoCodec, p->data);
                StorePacket(std::move(p));
                m_errors = 0;
            } else {
                ++m_errors;
            }
            slot = (slot + 1) % NvencEncoder::kSlots;
        }
        if (m_errors > 30 && !m_restartPosted) {
            Log(L"Too many encoder errors, asking for restart");
            m_restartPosted = true;
            PostMessageW(m_notify, WM_APP_RESTART, 0, 0);
            return;
        }
    }
}

void Recorder::EncodeLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // Normal priority (inside a below-normal, efficiency-mode process): never competes with the game.
    if (m_nvenc) {
        NvencLoop();
        CoUninitialize();
        return;
    }

    ComPtr<IMFMediaEventGenerator> gen;
    if (SUCCEEDED(m_mft.As(&gen))) {
        auto* pump = new EventPump(gen.Get());
        HANDLE waits[2] = {m_stopEvent, pump->Ready()};
        bool run = true;
        while (run) {
            HRESULT hr = pump->Request();
            if (FAILED(hr)) {
                Log(L"Encoder event request failed: 0x%08X", (unsigned)hr);
                break;
            }
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) break;
            ComPtr<IMFMediaEvent> ev;
            if (!pump->Take(ev)) {
                Log(L"Encoder event stream ended");
                break;
            }
            MediaEventType type = MEUnknown;
            ev->GetType(&type);
            if (type == METransformNeedInput) {
                if (!FeedFrame()) run = false;
            } else if (type == METransformHaveOutput) {
                DrainOutput();
            }
            if (m_errors > 30 && !m_restartPosted) {
                Log(L"Too many encoder errors, asking for restart");
                m_restartPosted = true;
                PostMessageW(m_notify, WM_APP_RESTART, 0, 0);
                run = false;
            }
        }
        pump->Release();  // a pending callback keeps its own reference
    }

    CoUninitialize();
}

bool Recorder::FeedFrame() {
    for (;;) {
        int64_t t = 0;
        if (!WaitNextTick(t)) return false;

        ComPtr<IMFSample> sample;
        HRESULT hr = m_alloc->AllocateSample(&sample);
        if (FAILED(hr)) continue;  // all GPU buffers busy (encoder behind) -> skip this frame

        ComPtr<IMFMediaBuffer> buf;
        ComPtr<IMFDXGIBuffer> dxBuf;
        ComPtr<ID3D11Texture2D> tex;
        UINT sub = 0;
        if (FAILED(sample->GetBufferByIndex(0, &buf)) || FAILED(buf.As(&dxBuf)) ||
            FAILED(dxBuf->GetResource(IID_PPV_ARGS(&tex)))) {
            ++m_errors;
            continue;
        }
        dxBuf->GetSubresourceIndex(&sub);

        hr = E_FAIL;
        const bool haveFrame = m_cap->WithLatest([&](ID3D11Texture2D* src) { hr = m_conv->Convert(src, tex.Get(), sub); });
        if (!haveFrame) continue;  // capture hasn't delivered the first frame yet
        if (FAILED(hr)) {
            if (m_errors++ < 5) Log(L"GPU convert failed: 0x%08X", (unsigned)hr);
            continue;
        }

        DWORD maxLen = 0;
        if (SUCCEEDED(buf->GetMaxLength(&maxLen))) buf->SetCurrentLength(maxLen);
        sample->SetSampleTime(t);
        sample->SetSampleDuration(m_frameDur);

        // Safety net: make sure there is a keyframe at least every 2 s so the
        // buffer can always be trimmed and every clip starts cleanly.
        if (m_codec && t - m_lastKeyTime > 2 * kHnsPerSec) {
            SetCodecU32(m_codec.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
            m_lastKeyTime = t;
        }

        hr = m_mft->ProcessInput(m_inId, sample.Get(), 0);
        if (FAILED(hr)) {
            if (m_errors++ < 5) Log(L"Encoder ProcessInput failed: 0x%08X", (unsigned)hr);
            continue;
        }
        m_errors = 0;
        return true;
    }
}

void Recorder::DrainOutput() {
    MFT_OUTPUT_STREAM_INFO info{};
    m_mft->GetOutputStreamInfo(m_outId, &info);

    MFT_OUTPUT_DATA_BUFFER ob{};
    ob.dwStreamID = m_outId;
    ComPtr<IMFSample> own;
    if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
        ComPtr<IMFMediaBuffer> b;
        if (FAILED(MFCreateSample(&own)) || FAILED(MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, 4 << 20), &b)))
            return;
        own->AddBuffer(b.Get());
        ob.pSample = own.Get();
    }

    DWORD status = 0;
    HRESULT hr = m_mft->ProcessOutput(0, 1, &ob, &status);
    if (ob.pEvents) ob.pEvents->Release();
    IMFSample* s = ob.pSample;
    auto releaseSample = [&] {
        if (s && !own) s->Release();
    };

    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        ComPtr<IMFMediaType> t;
        if (SUCCEEDED(m_mft->GetOutputAvailableType(m_outId, 0, &t))) m_mft->SetOutputType(m_outId, t.Get(), 0);
        Log(L"Encoder output format changed");
        releaseSample();
        return;
    }
    if (FAILED(hr) || !s) {
        if (m_errors++ < 5) Log(L"Encoder ProcessOutput failed: 0x%08X", (unsigned)hr);
        releaseSample();
        return;
    }

    auto p = std::make_shared<VideoPacket>();
    ComPtr<IMFMediaBuffer> buf;
    if (SUCCEEDED(s->ConvertToContiguousBuffer(&buf))) {
        BYTE* data = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
            p->data.assign(data, data + len);
            buf->Unlock();
        }
    }
    LONGLONG t = 0, d = 0;
    s->GetSampleTime(&t);
    s->GetSampleDuration(&d);
    p->time = t;
    p->duration = d > 0 ? d : m_frameDur;
    p->key = MFGetAttributeUINT32(s, MFSampleExtension_CleanPoint, 0) != 0 || ContainsIdr(p->data);
    releaseSample();

    if (!p->data.empty()) StorePacket(std::move(p));
}

void Recorder::StorePacket(std::shared_ptr<VideoPacket> p) {
    if (p->key) m_lastKeyTime = p->time;
    std::lock_guard<std::mutex> l(m_pktLock);
    if (m_packetCount++ == 0) Log(L"First encoded frame: %zu bytes, key=%d", p->data.size(), p->key ? 1 : 0);
    if (p->key && m_videoCodec == Codec::H264) {  // HEVC/AV1 headers come from the encoder itself
        auto hdr = ExtractSpsPps(p->data);
        if (!hdr.empty()) m_seqHeader = std::move(hdr);
    }
    const int64_t newest = p->time;
    m_pkts.push_back(std::move(p));

    // Drop whole GOPs that are older than the clip length (+2 s of margin).
    const int64_t keep = (int64_t)(m_s.BufferSeconds() + 2) * kHnsPerSec;
    for (;;) {
        size_t next = 1;
        while (next < m_pkts.size() && !m_pkts[next]->key) ++next;
        if (next >= m_pkts.size() || newest - m_pkts[next]->time < keep) break;
        m_pkts.erase(m_pkts.begin(), m_pkts.begin() + (ptrdiff_t)next);
    }
    // Hard memory cap in case the encoder stops producing keyframes.
    while (!m_pkts.empty() && newest - m_pkts.front()->time > keep + 10 * kHnsPerSec) m_pkts.pop_front();
}

bool Recorder::SaveClip(HWND notify, int seconds, const std::wstring& name) {
    auto post = [notify](bool ok, std::wstring text) {
        PostMessageW(notify, WM_APP_CLIP_SAVED, ok ? 1 : 0, (LPARAM) new std::wstring(std::move(text)));
    };
    if (!m_running) {
        post(false, L"Recording is not running.");
        return false;
    }
    if (m_saving.exchange(true)) return false;

    ClipData clip;
    {
        std::lock_guard<std::mutex> l(m_pktLock);
        clip.video.assign(m_pkts.begin(), m_pkts.end());
        clip.seqHeader = m_seqHeader;
    }
    if (clip.video.empty()) {
        m_saving = false;
        post(false, L"Nothing recorded yet. Wait a few seconds and try again.");
        return false;
    }

    // Start at the last keyframe at or before (end - clip length).
    const auto& last = clip.video.back();
    const int64_t end = last->time + last->duration;
    const int64_t want = end - (int64_t)seconds * kHnsPerSec;
    size_t start = SIZE_MAX;
    for (size_t i = 0; i < clip.video.size(); ++i) {
        if (!clip.video[i]->key) continue;
        if (clip.video[i]->time <= want || start == SIZE_MAX)
            start = i;
        else
            break;
    }
    if (start == SIZE_MAX) {
        m_saving = false;
        post(false, L"No keyframe in buffer yet. Try again in a second.");
        return false;
    }
    clip.video.erase(clip.video.begin(), clip.video.begin() + (ptrdiff_t)start);
    if (m_videoCodec == Codec::H264) {
        auto hdr = ExtractSpsPps(clip.video.front()->data);
        if (!hdr.empty()) clip.seqHeader = std::move(hdr);
    }

    clip.width = m_w;
    clip.height = m_h;
    clip.fps = m_fps;
    clip.bitrate = m_bitrate;
    clip.codec = m_videoCodec;
    if (m_audio) m_audio->Extract(clip.video.front()->time, end, clip.audio);
    if (m_mic) m_mic->Extract(clip.video.front()->time, end, clip.mic);

    std::wstring folder = m_s.saveFolder;
    std::wstring path = folder + L"\\" + TimestampedName(name);
    for (int n = 2; GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES && n < 100; ++n)  // two saves in one second
        path = folder + L"\\" + TimestampedName(name).insert(TimestampedName(name).size() - 4, L"_" + std::to_wstring(n));

    std::thread([this, clip = std::move(clip), folder, path, post]() mutable {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
        const int64_t t0 = NowHns();
        HRESULT hr = WriteMp4(path, clip);
        const double secs = (double)(clip.video.back()->time - clip.video.front()->time) / kHnsPerSec;
        Log(L"Save %s: %zu frames (%.1f s), %zu audio frames, %zu mic frames, took %lld ms -> 0x%08X", path.c_str(), clip.video.size(),
            secs, clip.audio.size() / 2, clip.mic.size() / 2, (long long)((NowHns() - t0) / 10000), (unsigned)hr);
        if (SUCCEEDED(hr)) {
            post(true, path);
        } else {
            DeleteFileW(path.c_str());
            wchar_t b[200];
            swprintf_s(b, L"Writing the clip failed (error 0x%08X).", (unsigned)hr);
            post(false, b);
        }
        CoUninitialize();
        m_saving = false;
    }).detach();
    return true;
}

void Recorder::WaitForSave(DWORD timeoutMs) {
    const ULONGLONG until = GetTickCount64() + timeoutMs;
    while (m_saving && GetTickCount64() < until) Sleep(50);
}
