// Shared math and bounds for the low-bitrate VR background shown behind desktop mode.
// Both the PC streamer (pre-encode low-pass blur) and the headset (post-decode blur and
// dimming) derive blur strength from the stream's bits per pixel per frame so that
// compression artifacts are softened automatically as bitrate density drops.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rc {

inline constexpr int kVrBackdropMinBitrateMbps = 4;
inline constexpr int kVrBackdropMaxBitrateMbps = 30;
inline constexpr int kVrBackdropDefaultBitrateMbps = 10;

inline constexpr float kVrBackdropMinFps = 10.0f;
inline constexpr float kVrBackdropMaxFps = 30.0f;
inline constexpr float kVrBackdropDefaultFps = 24.0f;

inline constexpr float kVrBackdropMinBlurScale = 0.0f;
inline constexpr float kVrBackdropMaxBlurScale = 1.5f;
inline constexpr float kVrBackdropDefaultBlurScale = 1.0f;

inline int ClampVrBackdropBitrateMbps(int mbps) {
    return std::clamp(mbps, kVrBackdropMinBitrateMbps, kVrBackdropMaxBitrateMbps);
}

inline float ClampVrBackdropFps(float fps) {
    if (!std::isfinite(fps)) return kVrBackdropDefaultFps;
    return std::clamp(fps, kVrBackdropMinFps, kVrBackdropMaxFps);
}

inline float ClampVrBackdropBlurScale(float scale) {
    if (!std::isfinite(scale)) return kVrBackdropDefaultBlurScale;
    return std::clamp(scale, kVrBackdropMinBlurScale, kVrBackdropMaxBlurScale);
}

// Average bits allocated per pixel per frame.
inline double VrBackdropBitsPerPixel(double bitrateKbps, uint32_t width, uint32_t height, double fps) {
    if (!(bitrateKbps > 0.0) || width == 0 || height == 0 || !(fps > 0.0)) return 0.0;
    return (bitrateKbps * 1000.0) / (double(width) * double(height) * fps);
}

// Normalized blur amount in [0, 1] driven by bitrate density (bits per pixel per frame)
// and scaled by the user's blur preference (0 = off, 1 = automatic, >1 = softer).
inline float VrBackdropAutoBlur(double bitrateKbps, uint32_t width, uint32_t height, double fps,
                                float blurScale = kVrBackdropDefaultBlurScale) {
    const float scale = ClampVrBackdropBlurScale(blurScale);
    if (scale <= 0.001f) return 0.0f;

    const double bpp = VrBackdropBitsPerPixel(bitrateKbps, width, height, fps);
    if (!(bpp > 0.0)) return std::clamp(0.55f * scale, 0.0f, 1.0f);

    // Log-space mapping matches perceived codec quality across bitrates:
    // >= 0.16 bpp stays gently softened as a backdrop; <= 0.02 bpp reaches full blur.
    constexpr double kClearBpp = 0.16;
    constexpr double kNoisyBpp = 0.02;
    const double logSpan = std::log2(kClearBpp / kNoisyBpp);  // 3.0 octaves
    const double t = std::clamp(std::log2(kClearBpp / bpp) / logSpan, 0.0, 1.0);
    const double smooth = t * t * (3.0 - 2.0 * t);

    // Subtle baseline softness even at high bitrate density so desktop text stands out.
    const double baseBlur = 0.15 + 0.85 * smooth;
    return std::clamp(float(baseBlur) * scale, 0.0f, 1.0f);
}

// Pre-encode low-pass filter radius (in source pixels) on the PC streamer.
// Suppresses high-frequency detail before quantization so low bitrates produce less blocking.
inline float VrBackdropPcPreBlurPx(float blurAmount) {
    const float b = std::clamp(blurAmount, 0.0f, 1.0f);
    if (b <= 0.05f) return 0.0f;
    return 2.5f * ((b - 0.05f) / 0.95f);
}

// Post-decode blur radius (in full-frame pixels) on the headset compositor backdrop.
inline float VrBackdropHeadsetBlurPx(float blurAmount) {
    const float b = std::clamp(blurAmount, 0.0f, 1.0f);
    if (b <= 0.001f) return 0.0f;
    return 16.0f * b;
}

// Dimming factor applied to the VR backdrop so foreground desktop windows remain legible.
inline float VrBackdropBrightness(float skyBrightness) {
    if (!std::isfinite(skyBrightness)) skyBrightness = 1.0f;
    return std::clamp(skyBrightness * 0.62f, 0.18f, 1.0f);
}

}  // namespace rc
