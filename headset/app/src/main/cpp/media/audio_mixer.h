// Saturating stereo PCM16 mixing and scaling helpers for multi-host audio playback.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace rv {

inline constexpr int kMaxAudioChannels = 4;  // 0 = primary, 1..3 = companions

inline void ScaleStereoPcm16(int16_t* buf, int frames, float gain) {
    if (frames <= 0) return;
    if (gain <= 0.0001f) {
        std::memset(buf, 0, size_t(frames) * 2 * sizeof(int16_t));
        return;
    }
    if (std::fabs(gain - 1.f) <= 0.001f) return;
    const int samples = frames * 2;
    for (int i = 0; i < samples; ++i) {
        const int32_t scaled = int32_t(std::lround(float(buf[i]) * gain));
        buf[i] = int16_t(std::clamp(scaled, -32768, 32767));
    }
}

inline void MixStereoPcm16(int16_t* dst, const int16_t* src, int frames, float gain) {
    if (frames <= 0 || gain <= 0.0001f) return;
    const int samples = frames * 2;
    for (int i = 0; i < samples; ++i) {
        const int32_t sum = int32_t(dst[i]) + int32_t(std::lround(float(src[i]) * gain));
        dst[i] = int16_t(std::clamp(sum, -32768, 32767));
    }
}

}  // namespace rv
