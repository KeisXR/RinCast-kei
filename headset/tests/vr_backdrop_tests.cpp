// Host tests for the desktop VR background math (bitrate-density adaptive blur)
// and HeadsetSettings persistence.
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "app/settings.h"
#include "rc/platform.h"
#include "rc/vr_backdrop.h"

namespace rc { void Log(LogLevel, const char*, ...) {} }

namespace {

int g_failed = 0;

void Check(bool ok, const char* expr, int line) {
    if (!ok) {
        std::fprintf(stderr, "FAIL vr_backdrop_tests.cpp:%d: %s\n", line, expr);
        g_failed++;
    }
}

#define CHECK(x) Check((x), #x, __LINE__)

void TestBitrateDensityAndBlurCurve() {
    // 3664x1920 stereo @ 24 fps
    constexpr uint32_t kW = 3664, kH = 1920;
    constexpr double kFps = 24.0;

    const double bppHigh = rc::VrBackdropBitsPerPixel(30000.0, kW, kH, kFps);
    const double bppMid = rc::VrBackdropBitsPerPixel(10000.0, kW, kH, kFps);
    const double bppLow = rc::VrBackdropBitsPerPixel(4000.0, kW, kH, kFps);
    CHECK(bppHigh > bppMid && bppMid > bppLow);
    CHECK(bppHigh > 0.16 && bppMid > 0.05 && bppLow > 0.02);

    // Lower bitrate density must produce monotonically stronger blur.
    const float blurHigh = rc::VrBackdropAutoBlur(30000.0, kW, kH, kFps, 1.0f);
    const float blurMid = rc::VrBackdropAutoBlur(10000.0, kW, kH, kFps, 1.0f);
    const float blurLow = rc::VrBackdropAutoBlur(4000.0, kW, kH, kFps, 1.0f);
    const float blurTiny = rc::VrBackdropAutoBlur(1500.0, kW, kH, kFps, 1.0f);
    CHECK(blurHigh >= 0.14f && blurHigh <= 0.16f);
    CHECK(blurMid > blurHigh + 0.25f);
    CHECK(blurLow > blurMid + 0.25f);
    CHECK(blurTiny >= 0.99f && blurTiny <= 1.0f);

    // Higher fps at the same bitrate means lower bit density per frame -> stronger blur.
    const float blur24 = rc::VrBackdropAutoBlur(10000.0, kW, kH, 24.0, 1.0f);
    const float blur60 = rc::VrBackdropAutoBlur(10000.0, kW, kH, 60.0, 1.0f);
    CHECK(blur60 > blur24);

    // blurScale = 0 turns both PC pre-blur and headset blur completely off.
    const float blurOff = rc::VrBackdropAutoBlur(4000.0, kW, kH, kFps, 0.0f);
    CHECK(blurOff == 0.0f);
    CHECK(rc::VrBackdropPcPreBlurPx(blurOff) == 0.0f);
    CHECK(rc::VrBackdropHeadsetBlurPx(blurOff) == 0.0f);

    // Higher blurScale strengthens blur while staying clamped in [0, 1].
    const float blurBoosted = rc::VrBackdropAutoBlur(12000.0, kW, kH, kFps, 1.5f);
    const float blurDefault = rc::VrBackdropAutoBlur(12000.0, kW, kH, kFps, 1.0f);
    CHECK(blurBoosted > blurDefault && blurBoosted <= 1.0f);

    // PC pre-blur and headset post-blur radii scale monotonically with blur amount.
    CHECK(rc::VrBackdropPcPreBlurPx(blurLow) > rc::VrBackdropPcPreBlurPx(blurHigh));
    CHECK(rc::VrBackdropPcPreBlurPx(1.0f) <= 2.51f);
    CHECK(rc::VrBackdropHeadsetBlurPx(blurLow) > rc::VrBackdropHeadsetBlurPx(blurHigh));
    CHECK(std::fabs(rc::VrBackdropHeadsetBlurPx(1.0f) - 16.0f) < 1e-4f);

    // Invalid inputs stay finite and clamped.
    CHECK(rc::VrBackdropBitsPerPixel(0.0, kW, kH, kFps) == 0.0);
    CHECK(rc::VrBackdropBitsPerPixel(10000.0, 0, kH, kFps) == 0.0);
    const float fallback = rc::VrBackdropAutoBlur(0.0, 0, 0, 0.0, 1.0f);
    CHECK(std::isfinite(fallback) && fallback > 0.0f && fallback <= 1.0f);
    CHECK(rc::ClampVrBackdropBlurScale(NAN) == rc::kVrBackdropDefaultBlurScale);
    CHECK(rc::ClampVrBackdropFps(NAN) == rc::kVrBackdropDefaultFps);

    // Backdrop dimming stays below full brightness at nominal skyBrightness = 1.
    const float dimDefault = rc::VrBackdropBrightness(1.0f);
    const float dimLow = rc::VrBackdropBrightness(0.3f);
    const float dimHigh = rc::VrBackdropBrightness(1.6f);
    CHECK(dimDefault > 0.5f && dimDefault < 0.7f);
    CHECK(dimLow < dimDefault && dimLow >= 0.18f);
    CHECK(dimHigh > dimDefault && dimHigh <= 1.0f);
}

void TestSettingsRoundTrip() {
    rv::HeadsetSettings s;
    CHECK(!s.desktopVrBackground);
    CHECK(s.desktopVrBitrateMbps == rc::kVrBackdropDefaultBitrateMbps);
    CHECK(std::fabs(s.desktopVrBlur - rc::kVrBackdropDefaultBlurScale) < 1e-5f);

    s.desktopVrBackground = true;
    s.desktopVrBitrateMbps = 14;
    s.desktopVrBlur = 1.3f;

    const nlohmann::json j = s.ToJson();
    rv::HeadsetSettings loaded;
    loaded.FromJson(j);
    CHECK(loaded.desktopVrBackground == true);
    CHECK(loaded.desktopVrBitrateMbps == 14);
    CHECK(std::fabs(loaded.desktopVrBlur - 1.3f) < 1e-5f);

    // Out-of-range values from edited settings.json are clamped safely.
    nlohmann::json bad = j;
    bad["desktopVrBitrateMbps"] = 999;
    bad["desktopVrBlur"] = -5.0f;
    rv::HeadsetSettings clamped;
    clamped.FromJson(bad);
    CHECK(clamped.desktopVrBitrateMbps == rc::kVrBackdropMaxBitrateMbps);
    CHECK(clamped.desktopVrBlur == rc::kVrBackdropMinBlurScale);
}

}  // namespace

int main() {
    TestBitrateDensityAndBlurCurve();
    TestSettingsRoundTrip();
    if (g_failed) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failed);
        return EXIT_FAILURE;
    }
    std::printf("vr_backdrop_tests OK\n");
    return EXIT_SUCCESS;
}
