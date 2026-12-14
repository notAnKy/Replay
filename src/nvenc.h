#pragma once
#include "common.h"

struct ID3D11Device;
struct ID3D11Texture2D;

// Talks to the NVIDIA video encoder chip (NVENC) directly, the same way OBS does,
// without the Windows Media Foundation layer in between. Uses the NVENC library
// that ships with every NVIDIA driver (nvEncodeAPI64.dll); nothing is installed.
//
// Two ways to feed it:
//  - argbInput = true: give it the captured screen texture itself (BGRA). NVENC does the
//    colour conversion inside the encoder, so we skip our own conversion step entirely.
//    Only possible when recording at the screen's native resolution.
//  - argbInput = false: we scale/convert into its NV12 slot textures first (lower resolutions).
class NvencEncoder {
public:
    NvencEncoder();
    ~NvencEncoder();

    // codecUnsupported is set to true if this GPU can't encode `codec` (e.g. AV1 before RTX 40).
    bool Open(ID3D11Device* dev, UINT width, UINT height, UINT fps, UINT bitrate, bool argbInput, Codec codec,
              bool* codecUnsupported = nullptr);
    void Close();
    const std::vector<uint8_t>& SequenceHeader() const;

    static constexpr int kSlots = 2;
    // NV12 mode: fill InputTexture(slot), then Encode(slot).
    ID3D11Texture2D* InputTexture(int slot) const;
    HRESULT Encode(int slot, int64_t time, int64_t duration, VideoPacket& out);
    // ARGB mode: encode a captured screen texture directly.
    HRESULT EncodeTexture(ID3D11Texture2D* tex, int slot, int64_t time, int64_t duration, VideoPacket& out);

private:
    HRESULT EncodeRegistered(void* reg, int slot, int64_t time, int64_t duration, VideoPacket& out);
    void ClearExternal();

    struct Impl;
    std::unique_ptr<Impl> m_;
};
