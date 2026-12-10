#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "app/pose_schedule.h"
#include "app/refresh_rates.h"
#include "media/vr_queue_policy.h"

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
    // Symmetric folding wrap boundaries and invalid-input guards.
    for (double hz : {90.0, 120.0, 207.0}) {
        const double period = 1e9 / hz;
        CHECK(Near(rv::FoldVrPhaseSymmetric(0.5 * period, period), -0.5 * period, 1.0));
        CHECK(Near(rv::FoldVrPhaseSymmetric(0.95 * period, period), -0.05 * period, 1.0));
        CHECK(Near(rv::FoldVrPhaseSymmetric(-0.75 * period, period), 0.25 * period, 1.0));
        CHECK(Near(rv::FoldVrPhaseSymmetric(0.25 * period, period), 0.25 * period, 1.0));

        // High-margin early-arrival regression: target = -0.45T relative to latch.
        // An arrival at -0.70T (and circle-equivalent +0.30T) is 0.25T early relative to target
        // (so steering asks PC +0.25T later, NOT -0.75T earlier).
        const double highMargin = 0.45 * period;
        const double errEarly = rv::VrPhaseErrorToTarget(-0.70 * period, highMargin, period);
        CHECK(Near(errEarly, -0.25 * period, 1.0));
        CHECK(Near(rv::VrPhaseErrorToTarget(0.30 * period, highMargin, period), -0.25 * period, 1.0));
        CHECK(errEarly < highMargin);

        // Old -0.65T wrap cliff boundary must stay negative (early) rather than wrapping late.
        const double errCliff = rv::VrPhaseErrorToTarget(-0.66 * period, highMargin, period);
        CHECK(Near(errCliff, -0.21 * period, 1.0));
        CHECK(errCliff < highMargin);

        // On-target and late arrivals (before and after latch).
        CHECK(Near(rv::VrPhaseErrorToTarget(-0.45 * period, highMargin, period), 0.0, 1.0));
        const double errBeforeLatch = rv::VrPhaseErrorToTarget(-0.20 * period, highMargin, period);
        CHECK(Near(errBeforeLatch, 0.25 * period, 1.0));
        CHECK(errBeforeLatch <= highMargin);

        const double errJustPastLatch = rv::VrPhaseErrorToTarget(0.02 * period, highMargin, period);
        CHECK(Near(errJustPastLatch, 0.47 * period, 1.0));
        CHECK(errJustPastLatch > highMargin);

        const double modMargin = 0.25 * period;
        const double errPastLatch = rv::VrPhaseErrorToTarget(0.20 * period, modMargin, period);
        CHECK(Near(errPastLatch, 0.45 * period, 1.0));
        CHECK(errPastLatch > modMargin);

        // Immediate margin widen: meanRel = -0.30T, newMargin = 0.45T -> +0.15T error (shift -0.15T).
        CHECK(Near(rv::VrPhaseErrorToTarget(-0.30 * period, highMargin, period), 0.15 * period, 1.0));
    }

    CHECK(Near(rv::FoldVrPhaseSymmetric(1e6, 0.0), 0.0, 1e-6));
    CHECK(Near(rv::FoldVrPhaseSymmetric(std::numeric_limits<double>::quiet_NaN(), 1e7), 0.0, 1e-6));
    CHECK(Near(rv::VrPhaseErrorToTarget(1e6, 2e6, 0.0), 0.0, 1e-6));
    CHECK(Near(rv::VrPhaseErrorToTarget(std::numeric_limits<double>::infinity(), 2e6, 1e7), 0.0, 1e-6));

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

void TestVrQueueCatchUpPolicy() {
    const int64_t now = 1'000'000'000LL;
    const int64_t freshReader = now - 5'000'000LL;
    const int64_t staleReader = now - 150'000'000LL;
    CHECK(rv::MaxHeldForTotal(1, freshReader, now) == 0);
    CHECK(rv::MaxHeldForTotal(1, staleReader, now) == 1);
    CHECK(rv::MaxHeldForTotal(1, 0, now) == 1);
    CHECK(rv::MaxHeldForTotal(0, freshReader, now) == 0);
    CHECK(rv::MaxHeldForTotal(2, freshReader, now) == 1);

    constexpr int64_t kPeriod90Ns = 11'111'111LL;

    // 1) Persistent ~67% waiting=2 / 33% waiting=1 jitter (target=1) triggers trim at >=150 ms.
    {
        rv::VrQueueCatchUpWindow w;
        bool triggered = false;
        int triggeredAt = -1;
        for (int i = 0; i < 16; i++) {
            const size_t waiting = (i % 3 == 1) ? 1 : 2;
            const bool trim = w.Update(now + int64_t(i) * kPeriod90Ns, waiting, 1, true);
            if (trim) {
                triggered = true;
                triggeredAt = i;
                break;
            }
        }
        CHECK(triggered);
        CHECK(triggeredAt == 14);
        CHECK(w.startNs == 0 && w.latches == 0 && w.over == 0);
    }

    // 2) Occasional ~13% waiting=1 jitter (target=0) does not trigger trim and resets at >=150 ms.
    {
        rv::VrQueueCatchUpWindow w;
        bool triggered = false;
        for (int i = 0; i < 15; i++) {
            const size_t waiting = (i == 0 || i == 10) ? 1 : 0;
            if (w.Update(now + int64_t(i) * kPeriod90Ns, waiting, 0, true)) triggered = true;
        }
        CHECK(!triggered);
        CHECK(w.startNs == 0 && w.latches == 0 && w.over == 0);
    }

    // 3) catchUpAllowed == false resets window and never triggers.
    {
        rv::VrQueueCatchUpWindow w;
        CHECK(!w.Update(now, 2, 1, true));
        CHECK(w.startNs == now && w.latches == 1 && w.over == 1);
        CHECK(!w.Update(now + kPeriod90Ns, 2, 1, false));
        CHECK(w.startNs == 0 && w.latches == 0 && w.over == 0);
        bool triggered = false;
        for (int i = 2; i < 20; i++) {
            if (w.Update(now + int64_t(i) * kPeriod90Ns, 2, 1, false)) triggered = true;
        }
        CHECK(!triggered);
        CHECK(w.startNs == 0);
    }

    // 4a) Dip to target at 150 ms waits until the next waiting > target latch before 250 ms and trims there.
    {
        rv::VrQueueCatchUpWindow w;
        for (int i = 0; i < 14; i++) {
            CHECK(!w.Update(now + int64_t(i) * kPeriod90Ns, 2, 1, true));
        }
        CHECK(!w.Update(now + 14 * kPeriod90Ns, 1, 1, true));
        CHECK(w.startNs == now);
        CHECK(w.Update(now + 15 * kPeriod90Ns, 2, 1, true));
        CHECK(w.startNs == 0 && w.latches == 0 && w.over == 0);
    }

    // 4b) If waiting stays at target through kMaxWindowNs, the window resets without trimming.
    {
        rv::VrQueueCatchUpWindow w;
        for (int i = 0; i < 14; i++) {
            CHECK(!w.Update(now + int64_t(i) * kPeriod90Ns, 2, 1, true));
        }
        for (int i = 14; i <= 22; i++) {
            CHECK(!w.Update(now + int64_t(i) * kPeriod90Ns, 1, 1, true));
            CHECK(w.startNs == now);
        }
        CHECK(!w.Update(now + 23 * kPeriod90Ns, 1, 1, true));
        CHECK(w.startNs == 0 && w.latches == 0 && w.over == 0);
    }
}

void TestPoseSchedulePolicy() {
    constexpr int64_t kPeriod72Ns = 13'888'889LL;
    constexpr int64_t kPeriod90Ns = 11'111'111LL;
    constexpr int64_t kPeriod120Ns = 8'333'333LL;

    // 1) ComputePoseSafetyLeadNs at 72 / 90 / 120 Hz.
    CHECK(rv::ComputePoseSafetyLeadNs(0) == 0);
    CHECK(rv::ComputePoseSafetyLeadNs(kPeriod72Ns) == 5'500'000LL);
    CHECK(rv::ComputePoseSafetyLeadNs(kPeriod90Ns) == 5'000'000LL);
    CHECK(rv::ComputePoseSafetyLeadNs(kPeriod120Ns) == 3'750'000LL);

    // 2) StepPoseHold dual-pose (p10, target 0.5 ms).
    {
        // Converges from wait = 5.0 ms toward 0.5 ms without overshoot.
        double holdNs = 0.0;
        double waitNs = 5'000'000.0;
        for (int i = 0; i < 6; i++) {
            const double prevHold = holdNs;
            const auto step = rv::StepPoseHold(holdNs, int64_t(std::llround(waitNs)), kPeriod90Ns, true);
            CHECK(!step.wrappedBackward);
            CHECK(step.nextHoldNs > prevHold);
            waitNs -= (step.nextHoldNs - prevHold);
            holdNs = step.nextHoldNs;
        }
        CHECK(Near(waitNs / 1e6, 0.5, 0.05));
        CHECK(Near(holdNs / 1e6, 4.5, 0.05));

        // Slight overshoot (wait = 10.8 ms mod 11.111 ms) pulls backward in 1 tick (~ -0.689 ms).
        const auto overshoot = rv::StepPoseHold(5'000'000.0, 10'800'000LL, kPeriod90Ns, true);
        CHECK(!overshoot.wrappedBackward);
        CHECK(Near((overshoot.nextHoldNs - 5'000'000.0) / 1e6, -0.6894, 0.01));

        // Crossing 0.90 * p (10.2 ms at 90 Hz) stays smoothly at 10.2 ms without cliff reset to 0.
        const auto pastNinety = rv::StepPoseHold(9'000'000.0, 2'350'000LL, kPeriod90Ns, true);
        CHECK(!pastNinety.wrappedBackward);
        CHECK(Near(pastNinety.nextHoldNs / 1e6, 10.2025, 0.01));

        // Backward wrap across 0 sets wrappedBackward = true and wraps into [0, p).
        const auto wrap = rv::StepPoseHold(300'000.0, 10'800'000LL, kPeriod90Ns, true);
        CHECK(wrap.wrappedBackward);
        CHECK(wrap.nextHoldNs >= 0.0 && wrap.nextHoldNs < double(kPeriod90Ns));
        CHECK(Near(wrap.nextHoldNs / 1e6, 10.7217, 0.01));
    }

    // 3) StepPoseHold single-pose (p02, target 1.0 ms).
    {
        const auto negativePull = rv::StepPoseHold(4'000'000.0, -500'000LL, kPeriod90Ns, false);
        CHECK(!negativePull.wrappedBackward);
        CHECK(Near((negativePull.nextHoldNs - 4'000'000.0) / 1e6, -1.5, 0.01));

        const auto gentlePull = rv::StepPoseHold(4'000'000.0, 400'000LL, kPeriod90Ns, false);
        CHECK(!gentlePull.wrappedBackward);
        CHECK(Near((gentlePull.nextHoldNs - 4'000'000.0) / 1e6, -0.3, 0.01));
    }

    // 4) PlanFramePoses.
    {
        // Display-grid invariance: +/-1.5 ms jitter in nowNs keeps jitSendAtNs within <0.05 ms of display grid.
        double wakeLeadEma = 17'000'000.0;
        constexpr int64_t kDisplay0 = 100'000'000'000LL;
        constexpr double kHold = 6'000'000.0;
        const int64_t jitters[] = {-1'500'000LL, 1'500'000LL, -1'200'000LL, 1'400'000LL, -900'000LL, 1'100'000LL};
        for (int i = 0; i < 6; i++) {
            const int64_t displayNs = kDisplay0 + int64_t(i) * kPeriod90Ns;
            const int64_t nowNs = displayNs - 17'000'000LL + jitters[i];
            const auto plan = rv::PlanFramePoses(nowNs, displayNs, kPeriod90Ns, wakeLeadEma, kHold, false, false);
            CHECK(plan.count == 1);
            const int64_t idealGridJit = displayNs - 17'000'000LL + int64_t(kHold);
            CHECK(std::fabs(double(plan.slots[0].sendAtNs - idealGridJit) / 1e6) < 0.05);
        }

        // Dual-pose Case A (hold = 7.0 ms >= 5.0 ms): Safety at jit - 5.0 ms, JIT at jit, same display target.
        wakeLeadEma = 17'000'000.0;
        const int64_t nowBase = kDisplay0 - 17'000'000LL;
        const auto caseA = rv::PlanFramePoses(nowBase, kDisplay0, kPeriod90Ns, wakeLeadEma, 7'000'000.0, true, false);
        CHECK(caseA.count == 2);
        CHECK(caseA.slots[0].isBackup);
        CHECK(caseA.slots[0].targetOffsetNs == 0);
        CHECK(caseA.slots[0].mustRelocate);
        CHECK(!caseA.slots[1].isBackup);
        CHECK(caseA.slots[1].targetOffsetNs == 0);
        CHECK(caseA.slots[1].mustRelocate);
        CHECK(caseA.slots[0].sendAtNs < caseA.slots[1].sendAtNs);
        CHECK(caseA.slots[1].sendAtNs - caseA.slots[0].sendAtNs == 5'000'000LL);
        CHECK(caseA.slots[1].sendAtNs == nowBase + 7'000'000LL);

        // Dual-pose Case B (hold = 2.0 ms < 5.0 ms): JIT first (base + 2.0 ms), Safety second (base + 8.111 ms) for
        // next frame.
        wakeLeadEma = 17'000'000.0;
        const auto caseB = rv::PlanFramePoses(nowBase, kDisplay0, kPeriod90Ns, wakeLeadEma, 2'000'000.0, true, false);
        CHECK(caseB.count == 2);
        CHECK(!caseB.slots[0].isBackup);
        CHECK(caseB.slots[0].targetOffsetNs == 0);
        CHECK(caseB.slots[0].sendAtNs == nowBase + 2'000'000LL);
        CHECK(caseB.slots[1].isBackup);
        CHECK(caseB.slots[1].targetOffsetNs == kPeriod90Ns);
        CHECK(caseB.slots[1].mustRelocate);
        CHECK(caseB.slots[1].sendAtNs == nowBase + 2'000'000LL - 5'000'000LL + kPeriod90Ns);
        CHECK(caseB.slots[0].sendAtNs < caseB.slots[1].sendAtNs);

        // Backward-wrap bridge (bridgeBackwardWrap = true with hold = 10.5 ms).
        wakeLeadEma = 17'000'000.0;
        const auto bridged =
            rv::PlanFramePoses(nowBase, kDisplay0, kPeriod90Ns, wakeLeadEma, 10'500'000.0, true, true);
        CHECK(bridged.count == 3);
        CHECK(bridged.slots[0].isBackup && bridged.slots[0].sendAtNs == nowBase && !bridged.slots[0].mustRelocate);
        CHECK(bridged.slots[1].isBackup && bridged.slots[1].sendAtNs == nowBase + 5'500'000LL);
        CHECK(!bridged.slots[2].isBackup && bridged.slots[2].sendAtNs == nowBase + 10'500'000LL);
    }
}

}  // namespace

int main() {
    TestNormalize();
    TestSelectOptionsStandardRuntime();
    TestSelectOptionsContinuous207Hz();
    TestSelectOptionsDevMode240Hz();
    TestPhaseMarginBoundsAllRates();
    TestPhaseFoldingAndConcentration();
    TestVrQueueCatchUpPolicy();
    TestPoseSchedulePolicy();
    if (g_failures) {
        std::fprintf(stderr, "%d FAILURES\n", g_failures);
        return 1;
    }
    std::printf("refresh rate tests passed\n");
    return 0;
}
