#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "app/refresh_rates.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL refresh_rate_tests.cpp:%d: %s\n", line, expr);
        g_failures++;
    }
}

#define CHECK(x) Check((x), #x, __LINE__)

bool Near(double a, double b, double eps = 1e-3) { return std::fabs(a - b) <= eps; }

void TestNormalize() {
    // Horizon OS v2.7 dumpsys order: 90 duplicate, descending 207..72 with tiny float jitter.
    std::vector<float> raw = {90.0f, 90.00001f, 207.00003f, 144.00002f, 120.00001f, 72.00001f, -1.f, 0.f,
                              std::numeric_limits<float>::quiet_NaN()};
    const auto norm = rv::NormalizeRefreshRates(raw);
    CHECK(norm.size() == 5);
    CHECK(Near(norm[0], 72.00001f, 1e-4));
    CHECK(Near(norm[1], 90.0f, 1e-6));  // prefers cleaner integer duplicate
    CHECK(Near(norm[2], 120.00001f, 1e-4));
    CHECK(Near(norm[3], 144.00002f, 1e-4));
    CHECK(Near(norm[4], 207.00003f, 1e-4));
}

void TestSelectOptionsStandardRuntime() {
    // Classic Quest 2/3 list (<= 8 rates): kept verbatim.
    const std::vector<float> classic = {120.f, 72.f, 90.f, 80.f};
    const auto opts = rv::SelectRefreshRateOptions(classic, 90.f);
    CHECK(opts.size() == 4);
    CHECK(Near(opts[0], 72.f));
    CHECK(Near(opts[1], 80.f));
    CHECK(Near(opts[2], 90.f));
    CHECK(Near(opts[3], 120.f));
}

void TestSelectOptionsContinuous207Hz() {
    // Quest 3 Horizon OS v2.7 full-resolution range: every 1 Hz integer from 72..207 Hz.
    std::vector<float> full;
    for (int hz = 207; hz >= 72; --hz) full.push_back(float(hz) + 0.00002f);

    const auto opts = rv::SelectRefreshRateOptions(full, 90.f);
    const std::vector<float> expected = {72.f, 80.f, 90.f, 120.f, 144.f, 180.f, 200.f, 207.f};
    CHECK(opts.size() == expected.size());
    for (size_t i = 0; i < expected.size() && i < opts.size(); ++i) CHECK(Near(opts[i], expected[i], 0.01));

    // Preserves a non-tier saved setting (e.g. 96 Hz) when supported.
    const auto withCustom = rv::SelectRefreshRateOptions(full, 96.f);
    CHECK(withCustom.size() == expected.size() + 1);
    bool has96 = false;
    for (float r : withCustom)
        if (Near(r, 96.f, 0.01)) has96 = true;
    CHECK(has96);
}

void TestSelectOptionsDevMode240Hz() {
    std::vector<float> dev;
    for (int hz = 72; hz <= 240; ++hz) dev.push_back(float(hz));
    const auto opts = rv::SelectRefreshRateOptions(dev, 207.f);
    CHECK(!opts.empty());
    CHECK(Near(opts.front(), 72.f));
    CHECK(Near(opts.back(), 240.f));
    bool has207 = false;
    for (float r : opts)
        if (Near(r, 207.f, 0.01)) has207 = true;
    CHECK(has207);
}

void TestPhaseMarginBoundsAllRates() {
    const double rates[] = {60.0, 72.0, 80.0, 90.0, 120.0, 144.0, 180.0, 200.0, 207.0, 240.0};
    for (double hz : rates) {
        const double period = 1e9 / hz;
        const auto b = rv::ComputeVrPhaseMarginBounds(period);
        CHECK(b.padNs > 0.0);
        CHECK(b.slipBumpNs > 0.0);
        CHECK(b.minZeroQueueNs > 0.0 && b.minZeroQueueNs <= b.maxZeroQueueNs);
        CHECK(b.maxZeroQueueNs < 0.5 * period);
        CHECK(b.minQueuedNs > 0.0 && b.minQueuedNs <= b.maxQueuedNs);
        CHECK(b.maxQueuedNs < 0.5 * period);
        // Must never violate std::clamp precondition.
        const double c0 = std::clamp(0.0, b.minZeroQueueNs, b.maxZeroQueueNs);
        const double c1 = std::clamp(period, b.minQueuedNs, b.maxQueuedNs);
        CHECK(Near(c0, b.minZeroQueueNs, 1.0));
        CHECK(Near(c1, b.maxQueuedNs, 1.0));
    }

    // Backwards-compatibility at 72 Hz and 90 Hz.
    for (double hz : {72.0, 90.0}) {
        const double period = 1e9 / hz;
        const auto b = rv::ComputeVrPhaseMarginBounds(period);
        CHECK(Near(b.padNs, 0.8e6, 1.0));
        CHECK(Near(b.minZeroQueueNs, 2.5e6, 1.0));
        CHECK(Near(b.maxZeroQueueNs, 0.45 * period, 1.0));
        CHECK(Near(b.minQueuedNs, 2.0e6, 1.0));
        CHECK(Near(b.maxQueuedNs, 0.40 * period, 1.0));
        CHECK(Near(b.slipBumpNs, 0.35e6, 1.0));
    }
}

void TestPhaseFoldingAndConcentration() {
    // Frames arriving shortly after the late latch must stay positive (late), never wrap to negative (early).
    for (double hz : {90.0, 120.0}) {
        const double period = 1e9 / hz;
        CHECK(Near(rv::FoldVrPhaseRelativeToLatch(2.2e6, period), 2.2e6, 1.0));
        CHECK(rv::FoldVrPhaseRelativeToLatch(0.30 * period, period) > 0.0);
        CHECK(rv::FoldVrPhaseRelativeToLatch(-0.25 * period, period) < 0.0);
        CHECK(Near(rv::FoldVrPhaseRelativeToLatch(0.95 * period, period), -0.05 * period, 1.0));
    }

    // Concentration accepts tightly clustered arrivals and rejects uniform/bimodal jitter.
    double sinCluster = 0.0, cosCluster = 0.0;
    for (int i = 0; i < 10; i++) {
        const double ang = -0.2 + 0.01 * double(i);
        sinCluster += std::sin(ang);
        cosCluster += std::cos(ang);
    }
    CHECK(rv::IsPhaseConcentrationUsable(sinCluster, cosCluster, 10));

    double sinChaos = 0.0, cosChaos = 0.0;
    for (int i = 0; i < 10; i++) {
        const double ang = (i < 5) ? 0.0 : 3.141592653589793;
        sinChaos += std::sin(ang);
        cosChaos += std::cos(ang);
    }
    CHECK(!rv::IsPhaseConcentrationUsable(sinChaos, cosChaos, 10));
    CHECK(!rv::IsPhaseConcentrationUsable(0.0, 0.0, 0));
}

}  // namespace

int main() {
    TestNormalize();
    TestSelectOptionsStandardRuntime();
    TestSelectOptionsContinuous207Hz();
    TestSelectOptionsDevMode240Hz();
    TestPhaseMarginBoundsAllRates();
    TestPhaseFoldingAndConcentration();
    if (g_failures) {
        std::fprintf(stderr, "%d FAILURES\n", g_failures);
        return 1;
    }
    std::printf("refresh rate tests passed\n");
    return 0;
}
