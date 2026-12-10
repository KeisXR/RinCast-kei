#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rv {

// Wraps `v` into `[0, period)`.
inline double WrapPeriodPositive(double v, double period) {
    if (period <= 0.0) return 0.0;
    double r = std::fmod(v, period);
    if (r < 0.0) r += period;
    if (r >= period) r = 0.0;
    return r;
}

// Wraps `v` into `[-period/2, +period/2)`.
inline double FoldPeriodSigned(double v, double period) {
    if (period <= 0.0) return 0.0;
    return WrapPeriodPositive(v + 0.5 * period, period) - 0.5 * period;
}

// Lead time before the JIT pose at which an early backup ("safety") pose is sent when dual-pose
// tracking is enabled, bounded across supported headset refresh rates (72..240 Hz).
inline int64_t ComputePoseSafetyLeadNs(int64_t periodNs) {
    if (periodNs <= 0) return 0;
    return std::clamp(static_cast<int64_t>(std::llround(0.45 * double(periodNs))), int64_t(3'500'000LL),
                      int64_t(5'500'000LL));
}

struct PoseHoldStep {
    double nextHoldNs = 0.0;
    bool wrappedBackward = false;
};

// Updates the circular hold offset `[0, period)` from the PC's reported pose-wait percentile.
// In dual-pose mode, the safety pose guards the Wi-Fi tail so the primary JIT pose tracks p10
// toward 0.5 ms; in single-pose mode, it tracks p02 toward 1.0 ms. Removes any artificial dead
// zone near the top of the period so phases near `period` adjust smoothly without cliffs.
inline PoseHoldStep StepPoseHold(double curHoldNs, int64_t waitLowNs, int64_t periodNs, bool dualPose) {
    if (periodNs <= 0) return {0.0, false};
    const double p = double(periodNs);
    const double targetNs = dualPose ? 500'000.0 : 1'000'000.0;
    const double err = FoldPeriodSigned(double(waitLowNs) - targetNs, p);
    double step = 0.0;
    if (err >= 0.0) {
        step = 0.65 * err;
    } else if (err < -2'500'000.0) {
        // Large initial acquisition via the shorter circular path without overshoot.
        step = 0.65 * err;
    } else if (err < -targetNs) {
        // Poses actually missed the PC pickup window; pull back promptly.
        step = (dualPose ? 0.85 : 1.0) * err;
    } else {
        // Sub-target margin shortfall; pull back gently.
        step = 0.5 * err;
    }
    const double rawNext = WrapPeriodPositive(curHoldNs, p) + step;
    const bool wrappedBackward = rawNext < 0.0;
    return {WrapPeriodPositive(rawNext, p), wrappedBackward};
}

struct PlannedPoseSlot {
    int64_t sendAtNs = 0;
    int64_t targetOffsetNs = 0;
    bool isBackup = false;
    bool mustRelocate = false;
};

struct FramePosePlan {
    PlannedPoseSlot slots[3]{};
    int count = 0;
};

// Plans up to three outgoing pose slots for one headset frame anchored to a smoothed display grid
// (`displayNs - wakeLeadEmaNs`), isolating pose send timing from OpenXR wake jitter.
inline FramePosePlan PlanFramePoses(int64_t nowNs, int64_t displayNs, int64_t periodNs, double& wakeLeadEmaNs,
                                    double holdNs, bool dualPose, bool bridgeBackwardWrap) {
    FramePosePlan plan{};
    auto pushSlot = [&](int64_t sendAtNs, int64_t targetOffsetNs, bool isBackup, bool mustRelocate) {
        if (plan.count < 3) plan.slots[plan.count++] = {sendAtNs, targetOffsetNs, isBackup, mustRelocate};
    };
    if (periodNs <= 0) {
        pushSlot(nowNs, 0, false, false);
        return plan;
    }
    const double p = double(periodNs);
    const double rawLead = double(displayNs - nowNs);
    if (rawLead > 0.0 && rawLead < 4.0 * p) {
        if (wakeLeadEmaNs <= 0.0 || std::fabs(rawLead - wakeLeadEmaNs) > 0.5 * p)
            wakeLeadEmaNs = rawLead;
        else
            wakeLeadEmaNs += (rawLead - wakeLeadEmaNs) * 0.02;
    }
    int64_t baseNs = wakeLeadEmaNs > 0.0 ? (displayNs - int64_t(wakeLeadEmaNs)) : nowNs;
    const double clampedHold = WrapPeriodPositive(holdNs, p);
    int64_t jitSendAtNs = baseNs + int64_t(clampedHold);
    if (jitSendAtNs < nowNs - periodNs || jitSendAtNs > nowNs + 2 * periodNs) {
        if (rawLead > 0.0 && rawLead < 4.0 * p) wakeLeadEmaNs = rawLead;
        baseNs = nowNs;
        jitSendAtNs = nowNs + int64_t(clampedHold);
    }

    if (bridgeBackwardWrap && jitSendAtNs - nowNs > periodNs / 2) {
        // When hold wraps backward across 0 into late in the period, bridge the current vsync with
        // an immediate safety pose so SteamVR doesn't miss two refreshes.
        pushSlot(nowNs, 0, true, false);
    }
    if (dualPose) {
        const int64_t safetyLead = ComputePoseSafetyLeadNs(periodNs);
        if (int64_t(clampedHold) >= safetyLead) {
            const int64_t sAt = jitSendAtNs - safetyLead;
            pushSlot(sAt, 0, true, (sAt - nowNs) >= 300'000);
        } else {
            // JIT fires early in this frame; send the safety pose late in this frame predicting
            // for the *next* display refresh.
            const int64_t sAt = jitSendAtNs - safetyLead + periodNs;
            pushSlot(sAt, periodNs, true, true);
        }
    }
    pushSlot(jitSendAtNs, 0, false, (jitSendAtNs - nowNs) >= 300'000);
    std::stable_sort(plan.slots, plan.slots + plan.count,
                     [](const PlannedPoseSlot& a, const PlannedPoseSlot& b) { return a.sendAtNs < b.sendAtNs; });
    return plan;
}

}  // namespace rv
