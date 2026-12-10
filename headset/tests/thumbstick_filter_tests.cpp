// Host tests for capacitive touch-gated thumbstick filtering and its HeadsetSettings persistence.
#include <cstdio>
#include <cstdlib>

#include "../app/src/main/cpp/app/settings.h"
#include "../app/src/main/cpp/xr/thumbstick_filter.h"
#include "rc/platform.h"

using namespace rv;
using nlohmann::json;
namespace rc { void Log(LogLevel, const char*, ...) {} }

static void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

static bool SameStick(Vec2 a, Vec2 b) { return a.x == b.x && a.y == b.y; }

static void TestFilterThumbstick() {
    const Vec2 drift{0.18f, -0.27f};
    const Vec2 full{-0.95f, 0.85f};
    const Vec2 zero{0.f, 0.f};

    // Disabled: passes non-zero stick through regardless of touch sensor state or click.
    for (bool sensorActive : {false, true}) {
        for (bool touched : {false, true}) {
            for (bool clicked : {false, true}) {
                Check(SameStick(FilterThumbstick(drift, false, sensorActive, touched, clicked), drift),
                      "disabled passes stick through");
            }
        }
    }

    // Enabled + active touch sensor + untouched + unclicked: zeroes both small drift and full deflection.
    Check(SameStick(FilterThumbstick(drift, true, true, false, false), zero),
          "untouched stick zeroes small drift");
    Check(SameStick(FilterThumbstick(full, true, true, false, false), zero),
          "untouched stick zeroes full deflection");

    // Enabled + active touch sensor + touched: passes stick through unchanged.
    Check(SameStick(FilterThumbstick(drift, true, true, true, false), drift),
          "touched stick passes through");
    Check(SameStick(FilterThumbstick(full, true, true, true, false), full),
          "touched full stick passes through");

    // Enabled + active touch sensor + clicked (even if touch sensor momentarily drops): passes through.
    Check(SameStick(FilterThumbstick(full, true, true, false, true), full),
          "clicked untouched stick passes through");
    Check(SameStick(FilterThumbstick(full, true, true, true, true), full),
          "touched and clicked stick passes through");

    // Enabled + inactive touch sensor: safe fallback passes stick through unchanged.
    Check(SameStick(FilterThumbstick(full, true, false, false, false), full),
          "inactive touch sensor passes stick through");
}

static void TestSettings() {
    // Default is off.
    const HeadsetSettings def;
    Check(!def.ignoreUntouchedStick, "ignoreUntouchedStick is off by default");

    // JSON round-trip for true and false.
    for (bool value : {true, false}) {
        HeadsetSettings s;
        s.ignoreUntouchedStick = value;
        const json j = s.ToJson();
        Check(j.contains("ignoreUntouchedStick") && j["ignoreUntouchedStick"].get<bool>() == value, "saved");
        HeadsetSettings back;
        back.ignoreUntouchedStick = !value;
        back.FromJson(j);
        Check(back.ignoreUntouchedStick == value, "read back");
    }

    // Missing key in legacy JSON keeps the default (false).
    json old = def.ToJson();
    old.erase("ignoreUntouchedStick");
    HeadsetSettings fromOld;
    fromOld.FromJson(old);
    Check(!fromOld.ignoreUntouchedStick, "missing key defaults to false");

    // Wrong JSON type keeps default without throwing.
    json bad = def.ToJson();
    bad["ignoreUntouchedStick"] = "yes";
    HeadsetSettings fromBad;
    fromBad.FromJson(bad);
    Check(!fromBad.ignoreUntouchedStick, "wrong type keeps default");

    // Not sent to PC in StreamSettingsJson.
    HeadsetSettings enabled;
    enabled.ignoreUntouchedStick = true;
    const json stream = enabled.StreamSettingsJson();
    Check(!stream.contains("ignoreUntouchedStick"), "stream settings do not carry ignoreUntouchedStick");
}

int main() {
    TestFilterThumbstick();
    TestSettings();
    std::printf("thumbstick filter tests passed\n");
    return 0;
}
