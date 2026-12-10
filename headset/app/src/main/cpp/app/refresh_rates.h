#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace rv {

// Sorts runtime-reported display refresh rates ascending and merges duplicates within 0.5 Hz
// (Horizon OS v2.7+ can report rates in descending order and with minor float jitter such as
// 207.00003 or duplicate 90.0 entries across full/scaled panel modes).
inline std::vector<float> NormalizeRefreshRates(std::vector<float> rates) {
    rates.erase(std::remove_if(rates.begin(), rates.end(), [](float r) { return !std::isfinite(r) || r <= 0.f; }),
                rates.end());
    std::sort(rates.begin(), rates.end());
    std::vector<float> out;
    out.reserve(rates.size());
    for (float r : rates) {
        if (!out.empty() && std::fabs(r - out.back()) < 0.5f) {
            // Prefer the entry closer to an integer Hz when two modes share the same nominal rate.
            if (std::fabs(r - std::round(r)) < std::fabs(out.back() - std::round(out.back()))) out.back() = r;
            continue;
        }
        out.push_back(r);
    }
    return out;
}

// Picks the closest available rate to `wanted` (returns `wanted` when `available` is empty).
inline float ClosestRefreshRate(const std::vector<float>& available, float wanted) {
    if (available.empty()) return wanted;
    float best = available[0];
    for (float r : available)
        if (std::fabs(r - wanted) < std::fabs(best - wanted)) best = r;
    return best;
}

// Selects the refresh-rate choices shown in VR Settings.
// Runtimes with up to 8 rates (e.g. 72/80/90/120) are shown verbatim.
// Runtimes exposing extended/continuous rates (Horizon OS v2.7+ on Quest 3: up to 136+ integer
// rates from 72..207 Hz or 240 Hz) are curated to standard tiers plus the min/max and the user's
// currently selected rate so the settings page stays compact.
inline std::vector<float> SelectRefreshRateOptions(const std::vector<float>& available, float currentRate) {
    const std::vector<float> norm = NormalizeRefreshRates(available);
    if (norm.size() <= 8) return norm;

    static constexpr float kStandardTiers[] = {72.f, 80.f, 90.f, 120.f, 144.f, 180.f, 200.f, 207.f, 240.f};
    std::vector<float> chosen;
    chosen.reserve(12);

    auto addClosestWithin = [&](float target) {
        const float best = ClosestRefreshRate(norm, target);
        if (std::fabs(best - target) < 0.5f) chosen.push_back(best);
    };

    for (float tier : kStandardTiers) addClosestWithin(tier);
    chosen.push_back(norm.front());
    chosen.push_back(norm.back());
    if (currentRate > 0.f && std::isfinite(currentRate)) addClosestWithin(currentRate);
    return NormalizeRefreshRates(std::move(chosen));
}

// Period-scaled bounds for VR phase steering and post-slip margin nudges.
// Guarantees 0 < min <= max < 0.5 * periodNs at every display refresh rate (including 144-240 Hz,
// where fixed 2.0-2.5 ms floors would exceed 0.40-0.45 * period and cause std::clamp UB), while
// keeping 72/90 Hz constants identical to prior tuning.
struct VrPhaseMarginBounds {
    double padNs;
    double minZeroQueueNs;
    double maxZeroQueueNs;
    double minQueuedNs;
    double maxQueuedNs;
    double slipBumpNs;
};

inline VrPhaseMarginBounds ComputeVrPhaseMarginBounds(double periodNs) {
    const double maxZero = 0.45 * periodNs;
    const double maxQueued = 0.40 * periodNs;
    return {
        std::min(0.8e6, 0.12 * periodNs),
        std::min(2.5e6, 0.25 * periodNs),
        maxZero,
        std::min(2.0e6, 0.20 * periodNs),
        maxQueued,
        std::min(0.35e6, 0.05 * periodNs),
    };
}

// Folds a phase delta symmetrically into [-0.5 * periodNs, +0.5 * periodNs) so steering
// and arrival spread always take the shortest path on the display-period circle.
inline double FoldVrPhaseSymmetric(double deltaNs, double periodNs) {
    if (!(periodNs > 0.0) || !std::isfinite(deltaNs)) return 0.0;
    double r = std::fmod(deltaNs, periodNs);
    if (r >= 0.5 * periodNs) r -= periodNs;
    if (r < -0.5 * periodNs) r += periodNs;
    return r;
}

// Computes the shortest-path signed phase error (actual - target) in [-0.5 * periodNs, +0.5 * periodNs),
// where target is `marginNs` before the late latch (`-marginNs` relative to latch).
// Negative means earlier than target (PC should shift later, positive shiftNs); positive means
// later than target (PC should shift earlier, negative shiftNs).
inline double VrPhaseErrorToTarget(double actualRelToLatchNs, double marginNs, double periodNs) {
    if (!(periodNs > 0.0) || !std::isfinite(actualRelToLatchNs) || !std::isfinite(marginNs)) return 0.0;
    return FoldVrPhaseSymmetric(actualRelToLatchNs + marginNs, periodNs);
}

// Circular mean resultant length R = hypot(sum sin, sum cos) / count: close to 1 when arrival
// phases cluster tightly, close to 0 under uniform/bimodal jitter where circular mean is noisy.
inline bool IsPhaseConcentrationUsable(double sinSum, double cosSum, size_t count, double minConcentration = 0.35) {
    if (count == 0) return false;
    return std::hypot(sinSum, cosSum) / double(count) >= minConcentration;
}

}  // namespace rv
