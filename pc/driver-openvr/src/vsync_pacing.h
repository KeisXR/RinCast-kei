#pragma once

#include <cstdint>

namespace rcvr {

// Returns the first virtual vsync after `now` on `epoch + k * period`, guaranteed to fall at least
// half a period after `last` when `last` is non-zero (so slow positive slips never re-hit the
// same vsync twice).
inline int64_t NextVsyncAt(int64_t now, int64_t last, int64_t epoch, int64_t period) {
    if (period <= 0) return now;
    const int64_t diff = now - epoch;
    const int64_t q = diff >= 0 ? diff / period : -((-diff + period - 1) / period);
    int64_t next = epoch + (q + 1) * period;
    if (last && next - last < period / 2) next += period;
    return next;
}

struct PostPresentPlan {
    int64_t pacedVsync = 0;
    bool shouldSleep = true;
};

// Plans Hmd::PostPresent() pacing against the shifted target vsync (`NextVsyncAt(lastPaced,
// lastPaced, ...)`). Comparing `now` against the shifted target prevents positive vsync slips from
// looking like overruns and rewinding `m_pacedVsync` into the past, while genuine sub-period
// overruns advance `pacedVsync` monotonically to `target` without sleeping an extra refresh.
inline PostPresentPlan PlanPostPresent(int64_t now, int64_t lastPaced, int64_t epoch, int64_t period) {
    if (period <= 0) return {now, false};
    if (lastPaced != 0) {
        const int64_t target = NextVsyncAt(lastPaced, lastPaced, epoch, period);
        if (now < target) return {target, true};
        if (now < target + period) return {target, false};
    }
    return {NextVsyncAt(now, lastPaced, epoch, period), true};
}

}  // namespace rcvr
