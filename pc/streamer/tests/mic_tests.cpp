// Host tests for the headset microphone's noise suppression (audio/mic_denoiser): silence,
// how much steady noise it takes out, that its untouched path lines up with RNNoise's
// output, and that switching it on and off while audio flows never jumps. Run by ctest
// (pc/CMakeLists.txt).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "audio/mic_denoiser.h"

using namespace rcs;

static int g_failures = 0;
static void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        g_failures++;
    }
}

constexpr int kFrame = MicDenoiser::kFrame;
constexpr int kDelay = MicDenoiser::kDelayFrames * kFrame;

// Deterministic white noise, uniform in [-amplitude, amplitude].
static std::vector<int16_t> Noise(int samples, int amplitude, uint32_t seed = 12345) {
    std::vector<int16_t> out(samples);
    for (auto& s : out) {
        seed = seed * 1664525u + 1013904223u;
        s = int16_t(int((seed >> 8) % uint32_t(2 * amplitude + 1)) - amplitude);
    }
    return out;
}

// Runs `in` through a fresh denoiser in calls of `chunk` samples; enabledAt(frameIndex)
// says whether suppression is on for each call.
template <typename F>
static std::vector<int16_t> Run(const std::vector<int16_t>& in, int chunk, F enabledAt) {
    MicDenoiser d;
    std::vector<int16_t> out(in);
    for (size_t pos = 0, call = 0; pos < out.size(); pos += chunk, call++)
        d.Process(out.data() + pos, int(std::min<size_t>(chunk, out.size() - pos)), enabledAt(call));
    return out;
}

static double Rms(const std::vector<int16_t>& v, size_t from) {
    double sum = 0;
    for (size_t i = from; i < v.size(); i++) sum += double(v[i]) * v[i];
    return std::sqrt(sum / double(std::max<size_t>(1, v.size() - from)));
}

static int MaxStep(const std::vector<int16_t>& v) {
    int m = 0;
    for (size_t i = 1; i < v.size(); i++) m = std::max(m, std::abs(int(v[i]) - int(v[i - 1])));
    return m;
}

static void TestSilence() {
    const std::vector<int16_t> zeros(kFrame * 200, 0);
    const auto on = Run(zeros, kFrame, [](size_t) { return true; });
    const auto off = Run(zeros, kFrame, [](size_t) { return false; });
    Check(std::all_of(on.begin(), on.end(), [](int16_t s) { return s == 0; }), "silence stays silent with suppression on");
    Check(std::all_of(off.begin(), off.end(), [](int16_t s) { return s == 0; }), "silence stays silent with suppression off");
}

static void TestBypassIsDelayedInput() {
    const auto in = Noise(kFrame * 50, 8000);
    const auto off = Run(in, kFrame, [](size_t) { return false; });
    bool same = true;
    for (size_t i = 0; i < in.size(); i++) same &= off[i] == (i < size_t(kDelay) ? 0 : in[i - kDelay]);
    Check(same, "off: the input comes out unchanged, as late as RNNoise's output");
}

static void TestNoiseIsAttenuated() {
    const auto in = Noise(kFrame * 300, 3000);  // 3 s of steady broadband noise
    const auto on = Run(in, kFrame, [](size_t) { return true; });
    const auto off = Run(in, kFrame, [](size_t) { return false; });
    const size_t settled = kFrame * 100;  // after 1 s
    const double rmsOn = Rms(on, settled), rmsOff = Rms(off, settled);
    const double db = 20 * std::log10(rmsOff / std::max(rmsOn, 1e-9));
    std::printf("white noise: %.0f rms off, %.0f rms on (%.1f dB less)\n", rmsOff, rmsOn, db);
    Check(db > 6, "steady white noise drops by more than 6 dB");
}

// Something RNNoise takes for a voice: harmonics of a wandering 100-200 Hz pitch, swelling
// three times a second, over a little noise.
static std::vector<int16_t> Voice(int samples) {
    std::vector<int16_t> out(samples);
    uint32_t seed = 1;
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return double((seed >> 8) & 0xffff) / 32768.0 - 1.0;
    };
    const double pi = 3.14159265358979;
    double phase = 0, f0 = 140;
    for (int i = 0; i < samples; i++) {
        f0 = std::clamp(f0 + rnd() * 2, 100.0, 200.0);
        phase += f0 / 48000.0;
        double v = 0;
        for (int k = 1; k * f0 < 4000; k++) v += std::sin(2 * pi * k * phase) / k;
        const double swell = 0.5 + 0.5 * std::sin(2 * pi * 3.0 * i / 48000.0);
        out[i] = int16_t(std::clamp(6000 * v * swell + 300 * rnd(), -32768.0, 32767.0));
    }
    return out;
}

// The untouched signal must line up with RNNoise's output, or the on/off crossfade would
// blend two copies of the voice 10-20 ms apart. RNNoise scales each frequency bin by a real
// gain, so a voice it keeps correlates best with the input at its delay (its DC filter
// may shift that by a sample).
static void TestDryLinesUpWithWet() {
    const auto in = Voice(48000 * 3);
    const auto on = Run(in, kFrame, [](size_t) { return true; });
    const size_t from = 48000;
    const double keptDb = 20 * std::log10(Rms(on, from) / Rms(in, from));
    int best = -1;
    double bestCorr = 0;
    for (int lag = 0; lag <= 3 * kFrame; lag++) {
        double c = 0;
        for (size_t i = from; i < on.size(); i++) c += double(on[i]) * in[i - lag];
        if (best < 0 || c > bestCorr) best = lag, bestCorr = c;
    }
    std::printf("voice: %.1f dB through, RNNoise delay %d samples (dry path: %d)\n", keptDb, best, kDelay);
    Check(keptDb > -3, "a voice comes through");
    Check(std::abs(best - kDelay) <= 2, "the dry path is delayed as much as RNNoise's output");
}

// Switching on and off while audio flows: every sample lies between the always-on and the
// always-off outputs (one 10 ms linear crossfade between two aligned signals), so it can
// never jump further than either of them does.
static void TestLiveToggle() {
    std::vector<int16_t> in = Noise(kFrame * 400, 2000, 99);
    for (size_t i = 0; i < in.size(); i++)  // a loud 220 Hz tone over the noise
        in[i] = int16_t(std::clamp(in[i] + 12000.0 * std::sin(2 * 3.14159265358979 * 220.0 * double(i) / 48000.0),
                                   -32768.0, 32767.0));
    auto toggled = [](size_t call) { return (call / 7) % 2 == 0; };  // every 70 ms
    const auto on = Run(in, kFrame, [](size_t) { return true; });
    const auto off = Run(in, kFrame, [](size_t) { return false; });
    const auto mixed = Run(in, kFrame, toggled);
    bool between = true;
    for (size_t i = 0; i < in.size(); i++) {
        const int lo = std::min(on[i], off[i]) - 1, hi = std::max(on[i], off[i]) + 1;
        between &= mixed[i] >= lo && mixed[i] <= hi;
    }
    Check(between, "toggling only crossfades between the on and off signals");
    // A linear 480-sample crossfade adds at most |on - off| / 480 per sample to the steps.
    const int limit = std::max(MaxStep(on), MaxStep(off)) + 2 * 32768 / MicDenoiser::kFadeSamples + 2;
    std::printf("largest step: %d toggled, %d on, %d off\n", MaxStep(mixed), MaxStep(on), MaxStep(off));
    Check(MaxStep(mixed) <= limit, "toggling never jumps");
    // A fade runs over many calls of a few samples just the same.
    const auto small = Run(in, 120, [&](size_t call) { return toggled(call / 4); });
    Check(MaxStep(small) <= limit, "toggling in 2.5 ms calls never jumps");
}

// Calls that aren't whole 10 ms frames: same audio out, just later by the part that waits.
static void TestOddSizes() {
    const auto in = Noise(kFrame * 60, 8000, 5);
    const auto off = Run(in, 300, [](size_t) { return false; });
    // 300-sample calls: output starts once 300 + 479 processed samples wait, which is in
    // the 4th call (1200 in, 960 processed). The first three calls are silence, and after
    // that it is the input, delayed like whole frames are, without a hole.
    const size_t lead = 3 * 300 + kDelay;
    bool same = true;
    for (size_t i = 0; i < off.size(); i++) same &= off[i] == (i < lead ? 0 : in[i - lead]);
    Check(same, "calls of any size come out as one continuous stream");
}

int main() {
    TestSilence();
    TestBypassIsDelayedInput();
    TestNoiseIsAttenuated();
    TestDryLinesUpWithWet();
    TestLiveToggle();
    TestOddSizes();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("streamer mic tests passed\n");
    return 0;
}
