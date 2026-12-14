#include "muxer.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <algorithm>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace {

// Calls fn(nalStart, nalEnd) for every NAL unit in an Annex B stream.
template <typename Fn>
void ForEachNal(const std::vector<uint8_t>& d, Fn fn) {
    const size_t n = d.size();
    auto findStart = [&](size_t from, size_t& scLen) -> size_t {
        for (size_t k = from; k + 3 <= n; ++k) {
            if (d[k] == 0 && d[k + 1] == 0) {
                if (d[k + 2] == 1) { scLen = 3; return k; }
                if (k + 4 <= n && d[k + 2] == 0 && d[k + 3] == 1) { scLen = 4; return k; }
            }
        }
        return n;
    };
    size_t sc = 0;
    size_t pos = findStart(0, sc);
    while (pos < n) {
        size_t start = pos + sc;
        size_t sc2 = 0;
        size_t next = findStart(start, sc2);
        if (start < next) fn(start, next);
        pos = next;
        sc = sc2;
    }
}

HRESULT MakeSample(const void* data, DWORD size, int64_t time, int64_t dur, IMFSample** out) {
    ComPtr<IMFMediaBuffer> buf;
    HR_CHECK(MFCreateMemoryBuffer(size, &buf));
    BYTE* dst = nullptr;
    HR_CHECK(buf->Lock(&dst, nullptr, nullptr));
    memcpy(dst, data, size);
    buf->Unlock();
    HR_CHECK(buf->SetCurrentLength(size));
    ComPtr<IMFSample> s;
    HR_CHECK(MFCreateSample(&s));
    HR_CHECK(s->AddBuffer(buf.Get()));
    HR_CHECK(s->SetSampleTime(time));
    HR_CHECK(s->SetSampleDuration(dur));
    *out = s.Detach();
    return S_OK;
}

}  // namespace

std::vector<uint8_t> ExtractSpsPps(const std::vector<uint8_t>& d) {
    std::vector<uint8_t> sps, pps;
    ForEachNal(d, [&](size_t s, size_t e) {
        uint8_t type = d[s] & 0x1F;
        std::vector<uint8_t>* target = type == 7 ? &sps : type == 8 ? &pps : nullptr;
        if (target && target->empty()) {
            *target = {0, 0, 0, 1};
            target->insert(target->end(), d.begin() + s, d.begin() + e);
        }
    });
    if (sps.empty() || pps.empty()) return {};
    sps.insert(sps.end(), pps.begin(), pps.end());
    return sps;
}

bool ContainsIdr(const std::vector<uint8_t>& d) {
    bool idr = false;
    ForEachNal(d, [&](size_t s, size_t) {
        if ((d[s] & 0x1F) == 5) idr = true;
    });
    return idr;
}

bool IsKeyframe(Codec codec, const std::vector<uint8_t>& d) {
    if (codec == Codec::H264) return ContainsIdr(d);
    if (codec == Codec::HEVC) {
        bool irap = false;
        ForEachNal(d, [&](size_t s, size_t) {
            const int type = (d[s] >> 1) & 0x3F;
            if (type >= 16 && type <= 21) irap = true;  // BLA / IDR / CRA
        });
        return irap;
    }
    return false;
}

HRESULT WriteMp4(const std::wstring& path, const ClipData& c) {
    if (c.video.empty()) return E_INVALIDARG;

    ComPtr<IMFAttributes> attr;
    HR_CHECK(MFCreateAttributes(&attr, 2));
    attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

    ComPtr<IMFSinkWriter> w;
    HR_CHECK(MFCreateSinkWriterFromURL(path.c_str(), nullptr, attr.Get(), &w));

    // Video: pass-through (input type == output type), no re-encode.
    ComPtr<IMFMediaType> vt;
    HR_CHECK(MFCreateMediaType(&vt));
    vt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vt->SetGUID(MF_MT_SUBTYPE, c.codec == Codec::HEVC ? MFVideoFormat_HEVC
                             : c.codec == Codec::AV1  ? MFVideoFormat_AV1
                                                      : MFVideoFormat_H264);
    vt->SetUINT32(MF_MT_AVG_BITRATE, c.bitrate);
    vt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(vt.Get(), MF_MT_FRAME_SIZE, c.width, c.height);
    MFSetAttributeRatio(vt.Get(), MF_MT_FRAME_RATE, c.fps, 1);
    MFSetAttributeRatio(vt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (!c.seqHeader.empty()) vt->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, c.seqHeader.data(), (UINT32)c.seqHeader.size());

    DWORD vs = 0;
    HR_CHECK(w->AddStream(vt.Get(), &vs));
    HR_CHECK(w->SetInputMediaType(vs, vt.Get(), nullptr));

    // Audio: PCM in -> AAC out (Windows' built-in AAC encoder, tiny CPU cost, only at save time).
    std::vector<int16_t> mix;
    std::vector<const std::vector<int16_t>*> tracks;
    if (!c.mic.empty()) {
        mix.assign(std::max(c.audio.size(), c.mic.size()), 0);
        for (size_t i = 0; i < mix.size(); ++i) {
            int v = (i < c.audio.size() ? c.audio[i] : 0) + (i < c.mic.size() ? c.mic[i] : 0);
            mix[i] = (int16_t)std::clamp(v, -32768, 32767);
        }
        tracks.push_back(&mix);
        if (!c.audio.empty()) tracks.push_back(&c.audio);
        tracks.push_back(&c.mic);
    } else if (!c.audio.empty()) {
        tracks.push_back(&c.audio);
    }

    constexpr UINT32 rate = 48000;
    struct Track {
        const std::vector<int16_t>* pcm;
        DWORD stream;
        size_t pos;
    };
    std::vector<Track> at;
    for (const auto* pcm : tracks) {
        ComPtr<IMFMediaType> ao;
        HR_CHECK(MFCreateMediaType(&ao));
        ao->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        ao->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        ao->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        ao->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        ao->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        ao->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);  // 192 kbps
        DWORD as = 0;
        HR_CHECK(w->AddStream(ao.Get(), &as));

        ComPtr<IMFMediaType> ai;
        HR_CHECK(MFCreateMediaType(&ai));
        ai->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        ai->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        ai->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        ai->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        ai->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        ai->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        ai->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * 4);
        ai->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        HR_CHECK(w->SetInputMediaType(as, ai.Get(), nullptr));
        at.push_back({pcm, as, 0});
    }

    HR_CHECK(w->BeginWriting());

    const int64_t t0 = c.video.front()->time;
    auto writeAudioUntil = [&](int64_t rel) -> HRESULT {
        constexpr size_t chunk = 4800;  // 100 ms
        for (auto& t : at) {
            const auto& pcm = *t.pcm;
            const size_t frames = pcm.size() / 2;
            while (t.pos < frames && (int64_t)t.pos * kHnsPerSec / rate <= rel) {
                size_t n = std::min(chunk, frames - t.pos);
                ComPtr<IMFSample> s;
                HR_CHECK(MakeSample(&pcm[t.pos * 2], (DWORD)(n * 4), (int64_t)t.pos * kHnsPerSec / rate,
                                    (int64_t)n * kHnsPerSec / rate, &s));
                HR_CHECK(w->WriteSample(t.stream, s.Get()));
                t.pos += n;
            }
        }
        return S_OK;
    };

    for (const auto& p : c.video) {
        const int64_t rel = p->time - t0;
        HR_CHECK(writeAudioUntil(rel));
        ComPtr<IMFSample> s;
        HR_CHECK(MakeSample(p->data.data(), (DWORD)p->data.size(), rel, p->duration, &s));
        if (p->key) s->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
        HR_CHECK(w->WriteSample(vs, s.Get()));
    }
    HR_CHECK(writeAudioUntil(INT64_MAX / 2));

    HR_CHECK(w->Finalize());
    return S_OK;
}
