// Host tests for the desktop pipeline's pure parts: the HDR-to-SDR tone map and the monitor
// change detection. Run by ctest (pc/CMakeLists.txt).
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "capture/hdr_tonemap.h"
#include "capture/monitor_diff.h"
#include "input/clipboard_sync.h"
#include "stream/desktop_pacer.h"

using namespace rcs;

static int g_failures = 0;
static void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        g_failures++;
    }
}
static bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

static void TestSdrWhite() {
    Check(Near(hdr::SdrWhiteLevelToNits(1000), 80.f), "SDRWhiteLevel 1000 is 80 nits");
    Check(Near(hdr::SdrWhiteLevelToNits(2500), 200.f), "SDRWhiteLevel 2500 is 200 nits");
    Check(Near(hdr::SdrWhiteLevelToNits(0), 80.f), "an unset level reads as 80 nits");
    Check(Near(hdr::SdrScale(240.f), 3.f), "240 nits SDR white is scRGB 3.0");
    Check(Near(hdr::SdrScale(40.f), 1.f), "the scale never drops below 1");
}

static void TestToneMap() {
    // Identity below the knee.
    for (float v : {0.f, 0.1f, 0.5f, hdr::kKnee})
        Check(Near(hdr::ToneMapPeak(v), v), "values up to the knee pass unchanged");
    // Continuous, with slope 1, at the knee (a forward difference over e reads 1 - e / (2 (1 - knee))).
    const float e = 1e-3f;
    const float slope = (hdr::ToneMapPeak(hdr::kKnee + e) - hdr::ToneMapPeak(hdr::kKnee)) / e;
    Check(Near(slope, 1.f, 1e-2f), "the shoulder meets the knee with slope 1");
    // Monotonic and below 1 however bright.
    float last = 0;
    for (float v = 0; v < 200.f; v += 0.05f) {
        const float m = hdr::ToneMapPeak(v);
        Check(m >= last - 1e-6f, "the tone map never goes down");
        Check(m < 1.f + 1e-6f, "the tone map stays within SDR");
        last = m;
    }
    // SDR white stays near full white once encoded.
    float white[3] = {3.f, 3.f, 3.f}, out[3];
    hdr::ScRgbToSdr(white, hdr::SdrScale(240.f), out);
    Check(out[0] > 0.98f && Near(out[0], out[1]) && Near(out[1], out[2]), "SDR white lands within 2% of full, neutral");
    // SDR mid grey (linear 0.2 of SDR white) comes out as sRGB would encode it.
    float grey[3] = {0.6f, 0.6f, 0.6f};
    hdr::ScRgbToSdr(grey, 3.f, out);
    Check(Near(out[0], hdr::SrgbOetf(0.2f)), "SDR content below the knee is exact");
    // A bright red highlight keeps its hue: the channel ratios survive.
    float red[3] = {12.f, 3.f, 1.5f};
    hdr::ScRgbToSdr(red, 1.f, out);
    Check(out[0] <= 1.f && out[0] > out[1] && out[1] > out[2], "highlights keep their channel order");
    // Out-of-gamut (negative) scRGB clamps cleanly.
    float neg[3] = {-0.5f, 0.5f, 0.2f};
    hdr::ScRgbToSdr(neg, 1.f, out);
    Check(out[0] == 0.f && out[1] > 0.f, "negative scRGB clamps to 0");
}

static MonitorInfo Mon(const char* id, int index, int w, int h) {
    MonitorInfo m;
    m.id = id;
    m.index = index;
    m.width = w;
    m.height = h;
    return m;
}

static void TestMonitorDiff() {
    const std::vector<MonitorInfo> streamed = {Mon("A", 0, 2560, 1440), Mon("B", 1, 1920, 1080)};
    auto d = DiffMonitors(streamed, streamed, false);
    Check(!d.changed && d.keep.size() == 2, "nothing changed, nothing restarts");

    auto now = streamed;
    now[1].width = 1080;
    now[1].height = 1920;
    now[1].rotation = 90;
    d = DiffMonitors(streamed, now, false);
    Check(d.changed && d.keep.size() == 2, "a rotated monitor restarts, keeping both");

    now = streamed;
    now[0].hdrEnabled = true;
    now[0].sdrWhiteNits = 200;
    d = DiffMonitors(streamed, now, false);
    Check(d.changed, "switching HDR on restarts");

    auto hdrStreamed = now;
    now[0].sdrWhiteNits = 240;
    d = DiffMonitors(hdrStreamed, now, false);
    Check(d.changed, "moving SDR white under HDR restarts");

    now = {streamed[0]};
    d = DiffMonitors(streamed, now, false);
    Check(d.changed && d.keep.size() == 1 && d.keep[0] == "A", "an unplugged monitor leaves the others");

    now = streamed;
    now.push_back(Mon("C", 2, 1920, 1080));
    d = DiffMonitors(streamed, now, false);
    Check(!d.changed, "a new monitor doesn't disturb a chosen set");
    d = DiffMonitors(streamed, now, true);
    Check(d.changed, "a new monitor joins when every monitor was asked for");

    d = DiffMonitors({}, now, true);
    Check(!d.changed, "no streams, nothing to restart");
}

static void TestClipboardSync() {
    ClipboardSyncState st;
    std::string out;

    // Initial poll captures existing text without sending it out.
    Check(!st.OnLocalPoll(10, true, "old", out), "first poll initializes without echoing stale text");
    Check(!st.OnLocalPoll(10, true, "old", out), "unchanged sequence does not trigger sync");

    // Local copy triggers a single send.
    Check(st.OnLocalPoll(11, true, "hello", out) && out == "hello", "new local sequence sends text");
    Check(!st.OnLocalPoll(11, true, "hello", out), "same sequence after send does not resend");
    Check(!st.OnLocalPoll(12, true, "hello", out), "same text on new sequence is suppressed");

    // Remote text writes and absorbs the resulting local OS sequence bump.
    Check(st.OnRemoteText("from mac"), "new remote text is accepted");
    Check(!st.OnRemoteText("from mac"), "duplicate remote text is ignored");
    st.RecordLocalSeq(13);
    Check(!st.OnLocalPoll(13, true, "from mac", out), "local poll after writing remote text does not echo");

    // Copying original text again after an intermediate change still syncs.
    Check(st.OnLocalPoll(14, true, "hello", out) && out == "hello", "re-copying earlier text after change syncs");

    // Empty / non-text / oversized payloads are rejected.
    Check(!st.OnLocalPoll(15, false, "", out), "non-text clipboard change does not sync");
    Check(!st.OnRemoteText(""), "empty remote clipboard is rejected");
    const std::string tooBig(rc::kMaxClipboardBytes + 1, 'a');
    Check(!st.OnRemoteText(tooBig), "oversized remote clipboard is rejected");
    Check(!st.OnLocalPoll(16, true, tooBig, out), "oversized local clipboard is rejected");
}

static void TestDesktopPacer() {
    // Fixed-bitrate mode (adaptive=false) never drops to half rate even at low bits-per-pixel.
    DesktopPacer fixedPacer(60.f);
    const uint32_t fixedKbps = fixedPacer.EncoderKbps(5000, 3840, 2160, 40000, false);
    Check(fixedKbps == 5000 && !fixedPacer.HalfRate(), "non-adaptive desktop pacer never enables half-rate");
    Check(fixedPacer.Interval(true) == int64_t(1e9 / 60.f), "non-adaptive desktop pacer keeps full frame interval");

    // Adaptive mode with maxKbps inside the old 0.05..0.08 bpp dead band must recover once bitrate rises.
    DesktopPacer adaptivePacer(60.f);
    const uint32_t lowKbps = adaptivePacer.EncoderKbps(4000, 2560, 1440, 15000, true);
    Check(adaptivePacer.HalfRate() && lowKbps == 8000, "adaptive desktop pacer enters half-rate under severe drop");
    const uint32_t recoveredKbps = adaptivePacer.EncoderKbps(14500, 2560, 1440, 15000, true);
    Check(!adaptivePacer.HalfRate() && recoveredKbps == 14500, "adaptive desktop pacer exits half-rate near maxKbps");
}

int main() {
    TestSdrWhite();
    TestToneMap();
    TestMonitorDiff();
    TestClipboardSync();
    TestDesktopPacer();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("desktop tests passed\n");
    return 0;
}
