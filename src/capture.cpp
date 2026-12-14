#include "capture.h"

#include <unknwn.h>  // must come before C++/WinRT so .as<> works with classic COM interfaces
#include <d3d11.h>
#include <dxgi.h>

#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <mutex>

#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "d3d11.lib")

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

constexpr int32_t kPoolFrames = 3;  // one held by us, the rest for Windows to fill

struct ScreenCapture::Impl {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    wgd::Direct3D11::IDirect3DDevice rtDevice{nullptr};
    wgc::GraphicsCaptureItem item{nullptr};
    wgc::Direct3D11CaptureFramePool pool{nullptr};
    wgc::GraphicsCaptureSession session{nullptr};
    wgc::Direct3D11CaptureFramePool::FrameArrived_revoker revoker;
    winrt::Windows::Graphics::SizeInt32 poolSize{};

    // We keep the newest frame itself (no copy). The encoder reads it in place.
    std::mutex lock;
    wgc::Direct3D11CaptureFrame current{nullptr};
    ComPtr<ID3D11Texture2D> latest;  // texture of `current`
    int64_t minInterval = 0;         // skip frames arriving faster than this (100 ns)
    int64_t lastAccepted = 0;
    bool loggedFirst = false;
    uint64_t accepted = 0, skipped = 0;

    void OnFrame(const wgc::Direct3D11CaptureFramePool& sender, const winrt::Windows::Foundation::IInspectable&) {
        try {
            auto frame = sender.TryGetNextFrame();
            if (!frame) return;

            // A 200 Hz screen sends 200 frames/s; we only need ~60. Drop extras right away (costs nothing).
            const int64_t t = frame.SystemRelativeTime().count();
            if (lastAccepted && t - lastAccepted < minInterval) {
                ++skipped;
                frame.Close();
                return;
            }
            lastAccepted = t;
            ++accepted;

            auto size = frame.ContentSize();
            if (size.Width > 0 && size.Height > 0 &&
                (size.Width != poolSize.Width || size.Height != poolSize.Height)) {
                Log(L"Screen size changed to %dx%d", size.Width, size.Height);
                frame.Close();
                {
                    std::lock_guard<std::mutex> l(lock);
                    latest.Reset();
                    if (current) current.Close();
                    current = nullptr;
                }
                poolSize = size;
                sender.Recreate(rtDevice, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, kPoolFrames, size);
                return;
            }

            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> tex;
            winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&tex)));
            {
                std::lock_guard<std::mutex> l(lock);
                if (current) current.Close();  // give the previous buffer back to Windows
                current = frame;
                latest = tex;
            }
            if (!loggedFirst) {
                loggedFirst = true;
                D3D11_TEXTURE2D_DESC d{};
                tex->GetDesc(&d);
                Log(L"First captured frame: %ux%u, bind 0x%X", d.Width, d.Height, d.BindFlags);
            }
        } catch (winrt::hresult_error const& e) {
            Log(L"Capture frame error 0x%08X: %s", (unsigned)e.code().value, e.message().c_str());
        }
    }
};

ScreenCapture::ScreenCapture() : m_(std::make_unique<Impl>()) {}
ScreenCapture::~ScreenCapture() { Stop(); }

HRESULT ScreenCapture::Start(ID3D11Device* device, HMONITOR monitor, bool captureCursor, UINT fps, UINT& width,
                             UINT& height) {
    try {
        // Accept a frame at most every 0.75 frame-times: enough for smooth 30/60 FPS clips,
        // without the extra work a 144/200/240 Hz monitor would cause.
        m_->minInterval = kHnsPerSec * 3 / 4 / (fps ? fps : 60);
        m_->lastAccepted = 0;
        m_->dev = device;
        device->GetImmediateContext(&m_->ctx);

        ComPtr<IDXGIDevice> dxgi;
        HR_CHECK(device->QueryInterface(IID_PPV_ARGS(&dxgi)));
        winrt::com_ptr<::IInspectable> insp;
        HR_CHECK(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()));
        m_->rtDevice = insp.as<wgd::Direct3D11::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        HR_CHECK(interop->CreateForMonitor(monitor, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(m_->item)));

        m_->poolSize = m_->item.Size();
        m_->pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            m_->rtDevice, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, kPoolFrames, m_->poolSize);
        m_->revoker = m_->pool.FrameArrived(winrt::auto_revoke, {m_.get(), &Impl::OnFrame});
        m_->session = m_->pool.CreateCaptureSession(m_->item);

        using AI = winrt::Windows::Foundation::Metadata::ApiInformation;
        const wchar_t* cls = L"Windows.Graphics.Capture.GraphicsCaptureSession";
        if (AI::IsPropertyPresent(cls, L"IsCursorCaptureEnabled")) {
            try { m_->session.IsCursorCaptureEnabled(captureCursor); } catch (...) {}
        }
        if (AI::IsPropertyPresent(cls, L"IsBorderRequired")) {
            // Hide the yellow "being captured" border (Windows 11).
            try { m_->session.IsBorderRequired(false); } catch (...) { Log(L"Could not hide capture border"); }
        }
        if (AI::IsPropertyPresent(cls, L"MinUpdateInterval")) {
            // Ask Windows itself to send fewer frames (newer Windows 11). We also skip extras in OnFrame.
            try { m_->session.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{m_->minInterval}); } catch (...) {}
        }

        m_->session.StartCapture();
        width = (UINT)m_->poolSize.Width;
        height = (UINT)m_->poolSize.Height;
        Log(L"Screen capture started: %ux%u", width, height);
        return S_OK;
    } catch (winrt::hresult_error const& e) {
        Log(L"Screen capture start failed 0x%08X: %s", (unsigned)e.code().value, e.message().c_str());
        return e.code();
    }
}

void ScreenCapture::Stop() {
    try {
        m_->revoker.revoke();
        if (m_->session) m_->session.Close();
    } catch (...) {
    }
    {
        std::lock_guard<std::mutex> l(m_->lock);
        m_->latest.Reset();
        try {
            if (m_->current) m_->current.Close();
        } catch (...) {
        }
        m_->current = nullptr;
    }
    try {
        if (m_->pool) m_->pool.Close();
    } catch (...) {
    }
    if (m_->accepted || m_->skipped)
        Log(L"Capture stats: %llu frames used, %llu extra frames skipped", m_->accepted, m_->skipped);
    m_->accepted = m_->skipped = 0;
    m_->session = nullptr;
    m_->pool = nullptr;
    m_->item = nullptr;
    m_->rtDevice = nullptr;
    m_->ctx.Reset();
    m_->dev.Reset();
}

bool ScreenCapture::WithLatest(const std::function<void(ID3D11Texture2D*)>& fn) {
    std::lock_guard<std::mutex> l(m_->lock);
    if (!m_->latest) return false;
    fn(m_->latest.Get());
    return true;
}
