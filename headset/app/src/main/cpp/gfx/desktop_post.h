// How the PC's desktop pictures are adjusted on the headset: brightness, contrast and
// contrast-adaptive sharpening. No GL here: the shaders in scene.cpp do the same math per pixel
// (the functions below are their reference, and headset/tests checks them on the host).
#pragma once

#include <algorithm>
#include <cmath>

namespace rv {

struct DesktopPostProcess {
    static constexpr float kMinBrightness = 0.3f, kMaxBrightness = 1.5f;
    static constexpr float kMinContrast = 0.5f, kMaxContrast = 1.5f;
    static constexpr float kMinSharpening = 0.f, kMaxSharpening = 1.f;

    float brightness = 1.f;  // linear light multiplier
    float contrast = 1.f;    // S-curve strength around mid grey (1 = unchanged)
    float sharpening = 0.f;  // CAS strength, 0 = off

    DesktopPostProcess Clamped() const {
        auto safe = [](float v, float lo, float hi, float fallback) {
            return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
        };
        return {safe(brightness, kMinBrightness, kMaxBrightness, 1.f), safe(contrast, kMinContrast, kMaxContrast, 1.f),
                safe(sharpening, kMinSharpening, kMaxSharpening, 0.f)};
    }
    bool Sharpens() const { return sharpening > 0.001f; }
    bool Identity() const {
        return std::fabs(brightness - 1.f) < 1e-3f && std::fabs(contrast - 1.f) < 1e-3f && !Sharpens();
    }
    // The gamma-space multiplier that is `brightness` in linear light (the video's ~2.2 gamma).
    float GammaGain() const { return std::pow(brightness, 1.f / 2.2f); }
    bool operator==(const DesktopPostProcess& o) const {
        return brightness == o.brightness && contrast == o.contrast && sharpening == o.sharpening;
    }
    bool operator!=(const DesktopPostProcess& o) const { return !(*this == o); }
};

namespace desktop_post {

// Contrast on a gamma-encoded value: a symmetric power curve around mid grey. Black stays black
// and white stays white at any setting, so nothing is crushed or clipped; above 1 the mid-tones
// spread apart, below 1 they draw together.
inline float Contrast(float g, float contrast) {
    g = std::clamp(g, 0.f, 1.f);
    return g < 0.5f ? 0.5f * std::pow(2.f * g, contrast) : 1.f - 0.5f * std::pow(2.f - 2.f * g, contrast);
}

// CAS (after AMD FidelityFX CAS): how much of the four neighbours to take away from the centre.
// Low-contrast areas get the most, edges already near black or white the least, which is what
// keeps it from ringing. mn, mx: the darkest and brightest of the centre and its neighbours.
inline float SharpenWeight(float mn, float mx, float sharpening) {
    if (sharpening <= 0.001f || mx <= 0.f) return 0.f;
    const float amp = std::sqrt(std::clamp(std::min(mn, 1.f - mx) / mx, 0.f, 1.f));
    // At most -1/5, CAS's own strongest: the normalisation (1 + 4w) stays well clear of zero.
    return -amp * 0.2f * std::clamp(sharpening, 0.f, 1.f);
}

// One channel, sharpened: centre and its four neighbours (up, down, left, right).
inline float Sharpen(float c, float n, float s, float e, float w, float sharpening) {
    const float mn = std::min({c, n, s, e, w}), mx = std::max({c, n, s, e, w});
    const float wt = SharpenWeight(mn, mx, sharpening);
    return std::clamp((c + wt * (n + s + e + w)) / (1.f + 4.f * wt), 0.f, 1.f);
}

// A gamma-encoded value through all of it but the sharpening: contrast, then brightness.
inline float Adjust(float g, const DesktopPostProcess& p) {
    return std::clamp(Contrast(g, p.contrast) * p.GammaGain(), 0.f, 1.f);
}

}  // namespace desktop_post
}  // namespace rv
