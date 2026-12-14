#include "nvenc.h"

#include <d3d11.h>

#include <map>
#include <vector>

#include "../third_party/nvenc/nvEncodeAPI.h"

namespace {

using PCreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
using PGetMaxVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);

}  // namespace

struct NvencEncoder::Impl {
    HMODULE dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api{};
    void* enc = nullptr;
    bool async = false;
    UINT w = 0, h = 0;
    uint32_t frameIdx = 0;

    struct Slot {
        ComPtr<ID3D11Texture2D> tex;
        NV_ENC_REGISTERED_PTR reg = nullptr;
        NV_ENC_OUTPUT_PTR bitstream = nullptr;
        HANDLE event = nullptr;
        bool eventRegistered = false;
    } slots[kSlots];

    bool argbInput = false;
    Codec codec = Codec::H264;
    std::vector<uint8_t> seqHeader;
    struct External {
        ComPtr<ID3D11Texture2D> tex;  // keeps the texture alive while registered
        NV_ENC_REGISTERED_PTR reg = nullptr;
    };
    std::map<ID3D11Texture2D*, External> external;

    const char* LastError() {
        if (enc && api.nvEncGetLastErrorString) return api.nvEncGetLastErrorString(enc);
        return "";
    }
};

NvencEncoder::NvencEncoder() : m_(std::make_unique<Impl>()) {}
NvencEncoder::~NvencEncoder() { Close(); }

ID3D11Texture2D* NvencEncoder::InputTexture(int slot) const { return m_->slots[slot].tex.Get(); }

const std::vector<uint8_t>& NvencEncoder::SequenceHeader() const { return m_->seqHeader; }

bool NvencEncoder::Open(ID3D11Device* dev, UINT width, UINT height, UINT fps, UINT bitrate, bool argbInput, Codec codec,
                        bool* codecUnsupported) {
    if (codecUnsupported) *codecUnsupported = false;
    Close();
    auto& m = *m_;
    m.w = width;
    m.h = height;

    // Only load it from System32 (where the NVIDIA driver puts it), never from anywhere else.
    m.dll = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m.dll) {
        Log(L"NVENC: nvEncodeAPI64.dll not found (not an NVIDIA GPU?)");
        return false;
    }
    auto getMax = (PGetMaxVersion)GetProcAddress(m.dll, "NvEncodeAPIGetMaxSupportedVersion");
    auto create = (PCreateInstance)GetProcAddress(m.dll, "NvEncodeAPICreateInstance");
    if (!getMax || !create) {
        Log(L"NVENC: entry points missing");
        Close();
        return false;
    }
    uint32_t maxVer = 0;
    getMax(&maxVer);
    const uint32_t needVer = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
    if (maxVer < needVer) {
        Log(L"NVENC: driver supports API %u.%u, need %u.%u. Update the NVIDIA driver.", maxVer >> 4, maxVer & 0xF,
            NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
        Close();
        return false;
    }

    m.api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (create(&m.api) != NV_ENC_SUCCESS) {
        Log(L"NVENC: NvEncodeAPICreateInstance failed");
        Close();
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp{};
    sp.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    sp.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    sp.device = dev;
    sp.apiVersion = NVENCAPI_VERSION;
    NVENCSTATUS st = m.api.nvEncOpenEncodeSessionEx(&sp, &m.enc);
    if (st != NV_ENC_SUCCESS) {
        Log(L"NVENC: open session failed (%d). Too many apps using NVENC at once?", (int)st);
        m.enc = nullptr;
        Close();
        return false;
    }

    // Does this GPU's encoder chip support the chosen format? (AV1 needs RTX 40 / 50.)
    const GUID codecGuid = codec == Codec::HEVC ? NV_ENC_CODEC_HEVC_GUID
                         : codec == Codec::AV1  ? NV_ENC_CODEC_AV1_GUID
                                                : NV_ENC_CODEC_H264_GUID;
    {
        uint32_t count = 0, got = 0;
        m.api.nvEncGetEncodeGUIDCount(m.enc, &count);
        std::vector<GUID> guids(count ? count : 1);
        m.api.nvEncGetEncodeGUIDs(m.enc, guids.data(), count, &got);
        bool supported = false;
        for (uint32_t i = 0; i < got; ++i)
            if (guids[i] == codecGuid) supported = true;
        if (!supported) {
            Log(L"NVENC: this GPU can't encode %s", CodecName(codec));
            if (codecUnsupported) *codecUnsupported = true;
            Close();
            return false;
        }
    }
    m.codec = codec;

    // Start from NVIDIA's own "P4 / low latency" preset, then set what we need.
    NV_ENC_PRESET_CONFIG pc{};
    pc.version = NV_ENC_PRESET_CONFIG_VER;
    pc.presetCfg.version = NV_ENC_CONFIG_VER;
    st = m.api.nvEncGetEncodePresetConfigEx(m.enc, codecGuid, NV_ENC_PRESET_P4_GUID, NV_ENC_TUNING_INFO_LOW_LATENCY, &pc);
    if (st != NV_ENC_SUCCESS) {
        Log(L"NVENC: preset config failed (%d) %S", (int)st, m.LastError());
        Close();
        return false;
    }
    NV_ENC_CONFIG cfg = pc.presetCfg;
    cfg.version = NV_ENC_CONFIG_VER;
    cfg.profileGUID = codec == Codec::HEVC ? NV_ENC_HEVC_PROFILE_MAIN_GUID
                    : codec == Codec::AV1  ? NV_ENC_AV1_PROFILE_MAIN_GUID
                                           : NV_ENC_H264_PROFILE_HIGH_GUID;
    cfg.gopLength = fps;     // keyframe every second -> clips start cleanly
    cfg.frameIntervalP = 1;  // no B-frames: simplest stream, lowest work
    cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    cfg.rcParams.averageBitRate = bitrate;
    cfg.rcParams.maxBitRate = bitrate;
    cfg.rcParams.vbvBufferSize = bitrate;  // 1 s buffer: better quality than streaming-style tiny buffers
    cfg.rcParams.vbvInitialDelay = bitrate;
    cfg.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;  // single pass: least work for the encoder chip
    cfg.rcParams.enableLookahead = 0;
    cfg.rcParams.enableAQ = 0;
    cfg.rcParams.enableTemporalAQ = 0;  // temporal AQ would use CUDA cores (the game's GPU power)
    // Colour info written into the file so players show the exact colours (BT.709, limited range).
    auto setVui = [](NV_ENC_CONFIG_H264_VUI_PARAMETERS& vui) {
        vui.videoSignalTypePresentFlag = 1;
        vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        vui.videoFullRangeFlag = 0;
        vui.colourDescriptionPresentFlag = 1;
        vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    };
    if (codec == Codec::H264) {
        auto& h264 = cfg.encodeCodecConfig.h264Config;
        h264.idrPeriod = fps;
        h264.repeatSPSPPS = 1;
        h264.level = NV_ENC_LEVEL_AUTOSELECT;
        setVui(h264.h264VUIParameters);
    } else if (codec == Codec::HEVC) {
        auto& hevc = cfg.encodeCodecConfig.hevcConfig;
        hevc.idrPeriod = fps;
        hevc.repeatSPSPPS = 1;
        hevc.level = NV_ENC_LEVEL_AUTOSELECT;
        hevc.tier = NV_ENC_TIER_HEVC_MAIN;
        hevc.chromaFormatIDC = 1;  // 4:2:0
        setVui(hevc.hevcVUIParameters);
    } else {
        auto& av1 = cfg.encodeCodecConfig.av1Config;
        av1.idrPeriod = fps;
        av1.repeatSeqHdr = 1;
        av1.outputAnnexBFormat = 0;  // "low overhead" OBU format, which is what MP4 files use
        av1.level = NV_ENC_LEVEL_AV1_AUTOSELECT;
        av1.tier = NV_ENC_TIER_AV1_0;
        av1.chromaFormatIDC = 1;
        av1.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        av1.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        av1.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        av1.colorRange = 0;
    }

    NV_ENC_INITIALIZE_PARAMS ip{};
    ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
    ip.encodeGUID = codecGuid;
    ip.presetGUID = NV_ENC_PRESET_P4_GUID;
    ip.tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY;
    ip.encodeWidth = width;
    ip.encodeHeight = height;
    ip.darWidth = width;
    ip.darHeight = height;
    ip.maxEncodeWidth = width;
    ip.maxEncodeHeight = height;
    ip.frameRateNum = fps;
    ip.frameRateDen = 1;
    ip.enablePTD = 1;
    ip.encodeConfig = &cfg;

    // Async mode: the driver signals an event when a frame is done, so we sleep instead of polling.
    ip.enableEncodeAsync = 1;
    st = m.api.nvEncInitializeEncoder(m.enc, &ip);
    m.async = st == NV_ENC_SUCCESS;
    if (!m.async) {
        Log(L"NVENC: async init failed (%d) %S, trying sync", (int)st, m.LastError());
        ip.enableEncodeAsync = 0;
        st = m.api.nvEncInitializeEncoder(m.enc, &ip);
        if (st != NV_ENC_SUCCESS) {
            Log(L"NVENC: initialize failed (%d) %S", (int)st, m.LastError());
            Close();
            return false;
        }
    }

    // The stream's header (H.264/HEVC: SPS/PPS(/VPS), AV1: sequence header) for the MP4 file.
    {
        uint8_t buf[1024] = {};
        uint32_t size = 0;
        NV_ENC_SEQUENCE_PARAM_PAYLOAD sp2{};
        sp2.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
        sp2.inBufferSize = sizeof(buf);
        sp2.spsppsBuffer = buf;
        sp2.outSPSPPSPayloadSize = &size;
        if (m.api.nvEncGetSequenceParams(m.enc, &sp2) == NV_ENC_SUCCESS && size > 0 && size <= sizeof(buf))
            m.seqHeader.assign(buf, buf + size);
        else
            Log(L"NVENC: couldn't read the sequence header");
    }

    m.argbInput = argbInput;
    for (auto& s : m.slots) {
        if (!argbInput) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;  // our GPU converter writes into it
        HRESULT hr = dev->CreateTexture2D(&td, nullptr, &s.tex);
        if (FAILED(hr)) {
            Log(L"NVENC: NV12 texture failed 0x%08X", (unsigned)hr);
            Close();
            return false;
        }

        NV_ENC_REGISTER_RESOURCE rr{};
        rr.version = NV_ENC_REGISTER_RESOURCE_VER;
        rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        rr.width = width;
        rr.height = height;
        rr.resourceToRegister = s.tex.Get();
        rr.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
        rr.bufferUsage = NV_ENC_INPUT_IMAGE;
        st = m.api.nvEncRegisterResource(m.enc, &rr);
        if (st != NV_ENC_SUCCESS) {
            Log(L"NVENC: register texture failed (%d) %S", (int)st, m.LastError());
            Close();
            return false;
        }
        s.reg = rr.registeredResource;
        }

        NV_ENC_CREATE_BITSTREAM_BUFFER bb{};
        bb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        st = m.api.nvEncCreateBitstreamBuffer(m.enc, &bb);
        if (st != NV_ENC_SUCCESS) {
            Log(L"NVENC: bitstream buffer failed (%d) %S", (int)st, m.LastError());
            Close();
            return false;
        }
        s.bitstream = bb.bitstreamBuffer;

        if (m.async) {
            s.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            NV_ENC_EVENT_PARAMS ep{};
            ep.version = NV_ENC_EVENT_PARAMS_VER;
            ep.completionEvent = s.event;
            if (m.api.nvEncRegisterAsyncEvent(m.enc, &ep) == NV_ENC_SUCCESS) s.eventRegistered = true;
        }
    }

    Log(L"NVENC direct: %ux%u @ %u fps, %u kbps, %s, P4 low-latency, %s, input %s, driver API %u.%u", width, height,
        fps, bitrate / 1000, CodecName(codec), m.async ? L"async" : L"sync",
        argbInput ? L"screen texture directly (no conversion)" : L"NV12", maxVer >> 4, maxVer & 0xF);
    return true;
}

HRESULT NvencEncoder::Encode(int slot, int64_t time, int64_t duration, VideoPacket& out) {
    return EncodeRegistered(m_->slots[slot].reg, slot, time, duration, out);
}

HRESULT NvencEncoder::EncodeTexture(ID3D11Texture2D* tex, int slot, int64_t time, int64_t duration, VideoPacket& out) {
    auto& m = *m_;
    // Windows rotates a few capture buffers; register each one with NVENC the first time we see it.
    auto it = m.external.find(tex);
    if (it == m.external.end()) {
        if (m.external.size() >= 8) ClearExternal();
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        if (d.Width != m.w || d.Height != m.h) return E_INVALIDARG;  // screen size changed: recorder restarts
        NV_ENC_REGISTER_RESOURCE rr{};
        rr.version = NV_ENC_REGISTER_RESOURCE_VER;
        rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        rr.width = d.Width;
        rr.height = d.Height;
        rr.resourceToRegister = tex;
        rr.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB;  // = BGRA in memory, what Windows capture gives us
        rr.bufferUsage = NV_ENC_INPUT_IMAGE;
        NVENCSTATUS st = m.api.nvEncRegisterResource(m.enc, &rr);
        if (st != NV_ENC_SUCCESS) {
            Log(L"NVENC: register screen texture failed (%d) %S", (int)st, m.LastError());
            return E_FAIL;
        }
        it = m.external.emplace(tex, Impl::External{tex, rr.registeredResource}).first;
    }
    return EncodeRegistered(it->second.reg, slot, time, duration, out);
}

void NvencEncoder::ClearExternal() {
    auto& m = *m_;
    for (auto& [ptr, e] : m.external)
        if (m.enc && e.reg) m.api.nvEncUnregisterResource(m.enc, e.reg);
    m.external.clear();
}

HRESULT NvencEncoder::EncodeRegistered(void* reg, int slot, int64_t time, int64_t duration, VideoPacket& out) {
    auto& m = *m_;
    auto& s = m.slots[slot];

    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = reg;
    NVENCSTATUS st = m.api.nvEncMapInputResource(m.enc, &map);
    if (st != NV_ENC_SUCCESS) {
        Log(L"NVENC: map failed (%d) %S", (int)st, m.LastError());
        return E_FAIL;
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = m.w;
    pic.inputHeight = m.h;
    pic.inputPitch = m.w;
    pic.inputBuffer = map.mappedResource;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.outputBitstream = s.bitstream;
    pic.completionEvent = m.async ? s.event : nullptr;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.inputTimeStamp = (uint64_t)time;
    pic.inputDuration = (uint64_t)duration;
    pic.frameIdx = m.frameIdx++;
    st = m.api.nvEncEncodePicture(m.enc, &pic);

    HRESULT result = S_OK;
    if (st == NV_ENC_SUCCESS) {
        if (m.async && WaitForSingleObject(s.event, 1000) != WAIT_OBJECT_0) {
            Log(L"NVENC: timed out waiting for frame");
            result = E_FAIL;
        } else {
            NV_ENC_LOCK_BITSTREAM lk{};
            lk.version = NV_ENC_LOCK_BITSTREAM_VER;
            lk.outputBitstream = s.bitstream;
            st = m.api.nvEncLockBitstream(m.enc, &lk);
            if (st == NV_ENC_SUCCESS) {
                auto* p = static_cast<const uint8_t*>(lk.bitstreamBufferPtr);
                out.data.assign(p, p + lk.bitstreamSizeInBytes);
                out.time = time;
                out.duration = duration;
                out.key = lk.pictureType == NV_ENC_PIC_TYPE_IDR ||
                          (m.codec == Codec::AV1 && lk.pictureType == NV_ENC_PIC_TYPE_I);
                m.api.nvEncUnlockBitstream(m.enc, s.bitstream);
            } else {
                Log(L"NVENC: lock bitstream failed (%d) %S", (int)st, m.LastError());
                result = E_FAIL;
            }
        }
    } else if (st != NV_ENC_ERR_NEED_MORE_INPUT) {
        Log(L"NVENC: encode failed (%d) %S", (int)st, m.LastError());
        result = E_FAIL;
    }

    m.api.nvEncUnmapInputResource(m.enc, map.mappedResource);
    return result;
}

void NvencEncoder::Close() {
    auto& m = *m_;
    ClearExternal();
    if (m.enc) {
        for (auto& s : m.slots) {
            if (s.eventRegistered) {
                NV_ENC_EVENT_PARAMS ep{};
                ep.version = NV_ENC_EVENT_PARAMS_VER;
                ep.completionEvent = s.event;
                m.api.nvEncUnregisterAsyncEvent(m.enc, &ep);
            }
            if (s.bitstream) m.api.nvEncDestroyBitstreamBuffer(m.enc, s.bitstream);
            if (s.reg) m.api.nvEncUnregisterResource(m.enc, s.reg);
        }
        m.api.nvEncDestroyEncoder(m.enc);
        m.enc = nullptr;
    }
    for (auto& s : m.slots) {
        if (s.event) CloseHandle(s.event);
        s = Impl::Slot{};
    }
    if (m.dll) {
        FreeLibrary(m.dll);
        m.dll = nullptr;
    }
    m.api = {};
    m.frameIdx = 0;
    m.seqHeader.clear();
}
