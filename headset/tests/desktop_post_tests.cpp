// Host tests for the desktop picture adjustments: the reference math the shaders follow
// (gfx/desktop_post.h) and the settings that carry them.
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "../app/src/main/cpp/app/settings.h"
#include "../app/src/main/cpp/gfx/desktop_post.h"
#include "rc/platform.h"

using namespace rv;
namespace rc { void Log(LogLevel, const char*, ...) {} }

static void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}
static bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

static void TestClamping() {
    const DesktopPostProcess wild{9.f, -3.f, 4.f};
    const DesktopPostProcess c = wild.Clamped();
    Check(Near(c.brightness, DesktopPostProcess::kMaxBrightness), "brightness clamps to its top");
    Check(Near(c.contrast, DesktopPostProcess::kMinContrast), "contrast clamps to its bottom");
    Check(Near(c.sharpening, DesktopPostProcess::kMaxSharpening), "sharpening clamps to its top");
    const DesktopPostProcess nan{std::nanf(""), INFINITY, -INFINITY};
    const DesktopPostProcess n = nan.Clamped();
    Check(Near(n.brightness, 1.f) && Near(n.contrast, 1.f) && Near(n.sharpening, 0.f), "non-numbers fall back to neutral");
    Check(DesktopPostProcess{}.Identity(), "the default changes nothing");
    Check(!DesktopPostProcess{1.f, 1.f, 0.35f}.Identity(), "sharpening is a change");
    Check(!DesktopPostProcess{1.f, 1.f, 0.0005f}.Sharpens(), "a hair above zero is still off");
}

static void TestContrast() {
    for (float c : {0.5f, 1.f, 1.5f}) {
        Check(Near(desktop_post::Contrast(0.f, c), 0.f), "black stays black at any contrast");
        Check(Near(desktop_post::Contrast(1.f, c), 1.f), "white stays white at any contrast");
        Check(Near(desktop_post::Contrast(0.5f, c), 0.5f), "mid grey is the pivot");
        float last = -1;
        for (float g = 0; g <= 1.0001f; g += 0.01f) {
            const float v = desktop_post::Contrast(g, c);
            Check(v >= last - 1e-6f, "contrast keeps the order of tones");
            last = v;
        }
    }
    Check(Near(desktop_post::Contrast(0.3f, 1.f), 0.3f), "contrast 1 changes nothing");
    Check(desktop_post::Contrast(0.25f, 1.5f) < 0.25f && desktop_post::Contrast(0.75f, 1.5f) > 0.75f,
          "more contrast spreads the mid-tones");
    Check(desktop_post::Contrast(0.25f, 0.5f) > 0.25f, "less contrast draws them together");
}

static void TestBrightness() {
    const DesktopPostProcess def;
    Check(Near(desktop_post::Adjust(0.42f, def), 0.42f), "the defaults leave a pixel as it is");
    const DesktopPostProcess dim{0.5f, 1.f, 0.f};
    Check(Near(std::pow(desktop_post::Adjust(1.f, dim), 2.2f), 0.5f, 1e-3f), "half brightness is half the light");
    Check(Near(desktop_post::Adjust(0.f, dim), 0.f), "dimming keeps black black");
    const DesktopPostProcess bright{1.5f, 1.f, 0.f};
    Check(desktop_post::Adjust(1.f, bright) <= 1.f, "brightening never leaves the range");
}

static void TestSharpen() {
    Check(Near(desktop_post::Sharpen(0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 1.f), 0.5f), "a flat area stays flat");
    Check(Near(desktop_post::Sharpen(0.6f, 0.4f, 0.4f, 0.4f, 0.4f, 0.f), 0.6f), "strength 0 is off");
    const float s = desktop_post::Sharpen(0.6f, 0.4f, 0.4f, 0.4f, 0.4f, 1.f);
    Check(s > 0.6f && s <= 1.f, "a bright detail on a darker ground stands out more");
    const float weak = desktop_post::Sharpen(0.6f, 0.4f, 0.4f, 0.4f, 0.4f, 0.35f);
    Check(weak > 0.6f && weak < s, "strength scales the effect");
    // Hard black-on-white text: CAS backs off (no ringing past the range).
    const float edge = desktop_post::Sharpen(1.f, 0.f, 1.f, 1.f, 1.f, 1.f);
    Check(edge >= 0.f && edge <= 1.f, "extreme edges stay within range");
    Check(desktop_post::SharpenWeight(0.f, 1.f, 1.f) == 0.f, "full-range neighbourhoods aren't sharpened");
    Check(desktop_post::SharpenWeight(0.4f, 0.6f, 1.f) >= -0.2f - 1e-6f, "the weight never passes CAS's strongest");
}

static void TestSettings() {
    HeadsetSettings s;
    Check(Near(s.desktopBrightness, 1.f) && Near(s.desktopContrast, 1.f) && Near(s.desktopSharpening, 0.35f),
          "new settings start neutral, with a little sharpening");
    s.desktopBrightness = 0.8f;
    s.desktopContrast = 1.2f;
    s.desktopSharpening = 0.f;
    HeadsetSettings r;
    r.FromJson(s.ToJson());
    Check(Near(r.desktopBrightness, 0.8f) && Near(r.desktopContrast, 1.2f) && Near(r.desktopSharpening, 0.f),
          "the adjustments survive saving");
    HeadsetSettings old;
    old.FromJson(nlohmann::json{{"curvature", 0.2f}});
    Check(Near(old.desktopSharpening, 0.35f), "settings from before keep the defaults");
    HeadsetSettings bad;
    bad.FromJson(nlohmann::json{{"desktopBrightness", 7}, {"desktopContrast", 0.1}, {"desktopSharpening", "x"}});
    Check(Near(bad.desktopBrightness, 1.5f) && Near(bad.desktopContrast, 0.5f) && Near(bad.desktopSharpening, 0.35f),
          "out-of-range or broken values load clamped");
    Check(bad.DesktopPost() == DesktopPostProcess{1.5f, 0.5f, 0.35f}, "DesktopPost() mirrors the settings");
}

int main() {
    TestClamping();
    TestContrast();
    TestBrightness();
    TestSharpen();
    TestSettings();
    std::printf("desktop post tests passed\n");
    return 0;
}
