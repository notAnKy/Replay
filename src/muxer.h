#pragma once
#include "common.h"

struct ClipData {
    std::vector<PacketPtr> video;       // starts with a keyframe
    std::vector<uint8_t> seqHeader;     // H.264 SPS+PPS (Annex B)
    UINT width = 0, height = 0, fps = 60, bitrate = 0;
    Codec codec = Codec::H264;
    std::vector<int16_t> audio;         // game/PC sound: 48 kHz stereo PCM, aligned to video[0].time (may be empty)
    std::vector<int16_t> mic;           // microphone, same format (empty = mic off)
};

// Writes already-encoded video straight into an MP4 (no re-encoding of video,
// so saving is near instant). Audio PCM is encoded to AAC here.
// Audio tracks: without mic, one track (game). With mic: 1 = game + mic mixed
// (what players, phones and most editors use), 2 = game only, 3 = mic only.
HRESULT WriteMp4(const std::wstring& path, const ClipData& clip);

// Finds SPS + PPS NAL units in an Annex B buffer. Returns empty if not found.
std::vector<uint8_t> ExtractSpsPps(const std::vector<uint8_t>& annexB);
bool ContainsIdr(const std::vector<uint8_t>& annexB);
// Keyframe check by looking inside the data (used if the encoder didn't say). AV1: false (encoder flags it).
bool IsKeyframe(Codec codec, const std::vector<uint8_t>& data);
