// Host tests for the microphone settings: noise suppression's default, its JSON round trip, and
// that the PC is told about it.
#include <cstdio>
#include <cstdlib>

#include "../app/src/main/cpp/app/settings.h"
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

static void TestDefaults() {
    const HeadsetSettings s;
    Check(s.micNoiseSuppression, "noise suppression is on by default");
}

static void TestRoundTrip() {
    for (bool value : {true, false}) {
        HeadsetSettings s;
        s.micNoiseSuppression = value;
        const json j = s.ToJson();
        Check(j.contains("micNoiseSuppression") && j["micNoiseSuppression"].get<bool>() == value, "saved");
        HeadsetSettings back;
        back.micNoiseSuppression = !value;
        back.FromJson(j);
        Check(back.micNoiseSuppression == value, "read back");
    }
    // Settings saved before the option existed keep it on.
    HeadsetSettings s;
    json old = s.ToJson();
    old.erase("micNoiseSuppression");
    HeadsetSettings back;
    back.FromJson(old);
    Check(back.micNoiseSuppression, "missing key defaults to on");
    // A wrong type is ignored rather than throwing.
    json bad = s.ToJson();
    bad["micNoiseSuppression"] = "yes";
    HeadsetSettings fromBad;
    fromBad.FromJson(bad);
    Check(fromBad.micNoiseSuppression, "a wrong type keeps the default");
}

static void TestStreamSettings() {
    HeadsetSettings s;
    for (bool value : {true, false}) {
        s.micNoiseSuppression = value;
        const json j = s.StreamSettingsJson();
        Check(j.contains("micNoiseSuppression"), "the PC is told about noise suppression");
        Check(j["micNoiseSuppression"].get<bool>() == value, "with its value");
    }
}

int main() {
    TestDefaults();
    TestRoundTrip();
    TestStreamSettings();
    std::printf("mic settings tests passed\n");
    return 0;
}
