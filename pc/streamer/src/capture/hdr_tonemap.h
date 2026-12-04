// HDR desktop (scRGB, FP16) to the SDR picture the encoder takes. The math here is the reference
// for the pixel shader in gpu.cpp (QuadRenderer::DrawHdrToSdr), which does the same per pixel;
// pc/streamer/tests checks it on the host.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rcs::hdr {

// scRGB is linear with 1.0 at 80 nits.
inline constexpr float kScRgbWhiteNits = 80.f;
// Up to here (of SDR white) colours pass unchanged; above it the shoulder rolls highlights off
// towards 1.0. Not 1.0 itself: something has to give way for HDR highlights to keep their
// shape, and this keeps SDR white within 2% of full (251 of 255 after the sRGB curve).
inline constexpr float kKnee = 0.9f;

// DISPLAYCONFIG_SDR_WHITE_LEVEL::SDRWhiteLevel: a multiplier of 80 nits, times 1000.
inline float SdrWhiteLevelToNits(uint32_t level) {
    if (level == 0) return kScRgbWhiteNits;
    return float(level) * kScRgbWhiteNits / 1000.f;
}

// What the scRGB values are divided by so that SDR white lands on 1.0. Never below 1: Windows
// doesn't put SDR white under 80 nits, and dividing by less would push SDR content into the
// shoulder.
inline float SdrScale(float sdrWhiteNits) { return std::max(sdrWhiteNits / kScRgbWhiteNits, 1.f); }

// The brightest channel through the shoulder: identity up to the knee, then an exponential
// roll-off that meets it with the same slope and never quite reaches 1.
inline float ToneMapPeak(float peak, float knee = kKnee) {
    if (peak <= knee) return peak;
    const float range = 1.f - knee;
    return knee + range * (1.f - std::exp(-(peak - knee) / range));
}

// Linear to sRGB-encoded, for a UNORM target without hardware sRGB conversion.
inline float SrgbOetf(float x) {
    x = std::clamp(x, 0.f, 1.f);
    return x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1.f / 2.4f) - 0.055f;
}

// One scRGB pixel to sRGB-encoded SDR. Negative scRGB values (colours outside sRGB's gamut) are
// clamped to 0; the whole colour is scaled by what the shoulder does to its brightest channel,
// so highlights keep their hue instead of drifting towards whichever channel clips first.
inline void ScRgbToSdr(const float in[3], float sdrScale, float out[3]) {
    float c[3];
    for (int i = 0; i < 3; i++) c[i] = std::max(in[i], 0.f) / sdrScale;
    const float peak = std::max({c[0], c[1], c[2]});
    const float k = peak > 0 ? ToneMapPeak(peak) / peak : 1.f;
    for (int i = 0; i < 3; i++) out[i] = SrgbOetf(c[i] * k);
}

}  // namespace rcs::hdr
