// Multi-host identifiers, OS detection, shortcut tables, audio mixing helpers, and settings
// round-trip tests (host-runnable without graphics or OpenXR).
#include "../app/src/main/cpp/app/multi_host.h"
#include "../app/src/main/cpp/app/settings.h"
#include "../app/src/main/cpp/app/shortcuts.h"
#include "../app/src/main/cpp/media/audio_mixer.h"
#include "rc/platform.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>

using namespace rv;
namespace rc { void Log(LogLevel, const char*, ...) {} }

static void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

static bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) < eps; }

int main() {
    // ---- OS detection ----
    Check(DetectHostOs("Windows") == HostOs::Windows, "detects Windows");
    Check(DetectHostOs("win32") == HostOs::Windows, "detects lowercase win32");
    Check(DetectHostOs("macOS") == HostOs::MacOS, "detects macOS");
    Check(DetectHostOs("Darwin 24.1") == HostOs::MacOS, "detects Darwin");
    Check(DetectHostOs("Linux") == HostOs::Linux, "detects Linux");
    Check(DetectHostOs("Ubuntu 24.04") == HostOs::Linux, "detects Ubuntu");
    Check(DetectHostOs("") == HostOs::Unknown, "empty OS is unknown");
    Check(DetectHostOs("FreeBSD") == HostOs::Unknown, "unrecognized OS is unknown");

    // ---- Stream slot mapping across primary and companion hosts ----
    std::set<uint16_t> seenSlots;
    Check(MakeStreamSlot(kPrimaryHost, rc::kVrStreamId) == rc::kVrStreamId, "VR stream remains slot 0");
    for (int host = 0; host < kMaxHosts; ++host) {
        for (uint8_t streamId = 1; streamId < rc::kMaxStreams; ++streamId) {
            const uint16_t slot = MakeStreamSlot(host, streamId);
            Check(slot != rc::kVrStreamId, "monitor slot never collides with VR slot");
            Check(seenSlots.insert(slot).second, "slots are disjoint across hosts and stream IDs");
            Check(SlotHost(slot) == host, "SlotHost recovers host index");
            Check(SlotStreamId(slot) == streamId, "SlotStreamId recovers wire stream ID");

            const std::string wid = MonitorWindowId(slot);
            uint16_t parsed = 0;
            Check(ParseMonitorWindowId(wid, parsed) && parsed == slot, "MonitorWindowId round-trips");
        }
    }
    uint16_t dummy = 999;
    Check(!ParseMonitorWindowId("dock", dummy), "rejects non-monitor window ID");
    Check(!ParseMonitorWindowId("monitor-", dummy), "rejects empty slot suffix");
    Check(!ParseMonitorWindowId("monitor-abc", dummy), "rejects non-numeric slot");
    Check(!ParseMonitorWindowId("monitor-12x", dummy), "rejects trailing garbage");
    Check(!ParseMonitorWindowId("monitor-99999", dummy), "rejects out-of-range uint16 slot");
    Check(dummy == 999, "failed parse preserves output parameter");

    // ---- OS-specific shortcuts ----
    size_t winCount = 0, macCount = 0;
    const DesktopShortcut* winSc = ShortcutsForOs(HostOs::Windows, winCount);
    const DesktopShortcut* macSc = ShortcutsForOs(HostOs::MacOS, macCount);
    Check(winCount == 8 && macCount == 8, "both OS shortcut tables have 8 items");
    Check(std::string(winSc[0].keysText) == "Alt+Tab" && winSc[0].chord[0] == 0x12 && winSc[0].chord[1] == 0x09,
          "Windows uses Alt+Tab for task switching");
    Check(std::string(macSc[0].keysText) == "Cmd+Tab" && macSc[0].chord[0] == 0x5B && macSc[0].chord[1] == 0x09,
          "macOS uses Cmd(Win VK)+Tab for app switching");
    // F11 single-key chord and Ctrl+Cmd+Q three-key chord
    Check(std::string(macSc[2].keysText) == "F11" && macSc[2].chord[0] == 0x7A && macSc[2].chord[1] == 0,
          "macOS Show Desktop uses single-key F11 chord");
    Check(std::string(macSc[3].keysText) == "Ctrl+Cmd+Q" && macSc[3].chord[0] == 0x11 && macSc[3].chord[1] == 0x5B &&
              macSc[3].chord[2] == 'Q',
          "macOS Lock Screen uses Ctrl+Cmd+Q");
    Check(macSc[4].chord[0] == 0x5B && macSc[4].chord[1] == 'C' && macSc[7].chord[1] == 0x20,
          "macOS copy and Spotlight use Command (0x5B)");

    // ---- Audio PCM16 scaling and saturating mix ----
    {
        int16_t buf[4] = {1000, -2000, 30000, -30000};
        ScaleStereoPcm16(buf, 2, 0.5f);
        Check(buf[0] == 500 && buf[1] == -1000 && buf[2] == 15000 && buf[3] == -15000, "scales PCM16 by 0.5");
        ScaleStereoPcm16(buf, 2, 0.0f);
        Check(buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0, "zero gain mutes to zero");
    }
    {
        int16_t dst[4] = {20000, -20000, 1000, -1000};
        const int16_t src[4] = {20000, -20000, 4000, 2000};
        MixStereoPcm16(dst, src, 2, 1.0f);
        Check(dst[0] == 32767 && dst[1] == -32768, "saturates overflowing sums to int16 bounds");
        Check(dst[2] == 5000 && dst[3] == 1000, "sums normal samples accurately");
        const int16_t mutedSrc[4] = {1234, -1234, 1234, -1234};
        MixStereoPcm16(dst, mutedSrc, 2, 0.0f);
        Check(dst[2] == 5000 && dst[3] == 1000, "zero-gain mix leaves destination untouched");
    }

    // ---- Settings round trip for companions & clipboard ----
    {
        HeadsetSettings saved;
        saved.autoReconnectCompanions = false;
        saved.companionAudio = false;
        saved.companionVolume = 0.65f;
        saved.clipboardSync = false;
        saved.savedCompanions.push_back({"mac-123", "MacBook Pro", "192.168.1.42", "macOS"});
        saved.savedCompanions.push_back({"pc-456", "Workstation", "192.168.1.50", "Windows"});

        HeadsetSettings loaded;
        loaded.FromJson(nlohmann::json::parse(saved.ToJson().dump()));
        Check(!loaded.autoReconnectCompanions, "autoReconnectCompanions persists");
        Check(!loaded.companionAudio, "companionAudio persists");
        Check(Near(loaded.companionVolume, 0.65f), "companionVolume persists");
        Check(!loaded.clipboardSync, "clipboardSync persists");
        Check(loaded.savedCompanions.size() == 2, "savedCompanions count persists");
        Check(loaded.savedCompanions[0].serverId == "mac-123" && loaded.savedCompanions[0].name == "MacBook Pro" &&
                  loaded.savedCompanions[0].lastAddress == "192.168.1.42" &&
                  loaded.savedCompanions[0].os == "macOS",
              "saved companion entry fields persist");

        // Clamping check
        HeadsetSettings clamped;
        clamped.FromJson(nlohmann::json{{"companionVolume", 2.5f}});
        Check(Near(clamped.companionVolume, 1.0f), "companionVolume clamps upper bound to 1.0");
        clamped.FromJson(nlohmann::json{{"companionVolume", -0.5f}});
        Check(Near(clamped.companionVolume, 0.0f), "companionVolume clamps lower bound to 0.0");
    }

    std::printf("multi_host_tests: OK\n");
    return 0;
}
