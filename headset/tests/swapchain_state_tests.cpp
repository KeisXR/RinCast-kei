#include <cstdio>

#include "xr/swapchain_state.h"

using namespace rv;

static int g_failures = 0;

#define CHECK(expr)                                                          \
    do {                                                                     \
        if (!(expr)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

int main() {
    // 1. Normal acquire -> wait -> release cycle.
    {
        SwapchainAcquireState st;
        int acquires = 0, waits = 0, releases = 0;
        const auto a = AcquireSwapchainStep(
            st, 3,
            [&](uint32_t& idx) {
                ++acquires;
                idx = 2;
                return kXrSuccess;
            },
            [&] {
                ++waits;
                return kXrSuccess;
            });
        CHECK(a.status == SwapchainAcquireStatus::Ready);
        CHECK(a.index == 2 && !a.retriedPendingWait);
        CHECK(acquires == 1 && waits == 1);
        CHECK(st.Ready() && !st.PendingWait() && st.acquiredIndex == 2);

        const auto r = ReleaseSwapchainStep(st, [&] {
            ++releases;
            return kXrSuccess;
        });
        CHECK(r.status == SwapchainReleaseStatus::Released);
        CHECK(releases == 1);
        CHECK(!st.Ready() && !st.PendingWait() && !st.acquired);
    }

    // 2. Wait timeout keeps the acquired index without releasing, and subsequent calls
    // retry only xrWaitSwapchainImage until it succeeds.
    {
        SwapchainAcquireState st;
        int acquires = 0, waits = 0, releases = 0;
        const auto t1 = AcquireSwapchainStep(
            st, 3,
            [&](uint32_t& idx) {
                ++acquires;
                idx = 1;
                return kXrSuccess;
            },
            [&] {
                ++waits;
                return kXrTimeoutExpired;
            });
        CHECK(t1.status == SwapchainAcquireStatus::WaitTimedOut);
        CHECK(t1.index == 1 && !t1.retriedPendingWait);
        CHECK(acquires == 1 && waits == 1);
        CHECK(!st.Ready() && st.PendingWait() && st.acquiredIndex == 1);

        // ReleaseImage while pending wait MUST NOT call xrReleaseSwapchainImage.
        const auto rPending = ReleaseSwapchainStep(st, [&] {
            ++releases;
            return kXrSuccess;
        });
        CHECK(rPending.status == SwapchainReleaseStatus::NotWaited);
        CHECK(releases == 0);
        CHECK(st.PendingWait() && st.acquiredIndex == 1);

        // Second timeout retries wait only (no duplicate acquire).
        const auto t2 = AcquireSwapchainStep(
            st, 3,
            [&](uint32_t& idx) {
                ++acquires;
                idx = 0;
                return kXrSuccess;
            },
            [&] {
                ++waits;
                return kXrTimeoutExpired;
            });
        CHECK(t2.status == SwapchainAcquireStatus::WaitTimedOut);
        CHECK(t2.index == 1 && t2.retriedPendingWait);
        CHECK(acquires == 1 && waits == 2);
        CHECK(!st.Ready() && st.PendingWait());

        // Recovery: wait finally returns XR_SUCCESS on the same index.
        const auto ok = AcquireSwapchainStep(
            st, 3,
            [&](uint32_t& idx) {
                ++acquires;
                idx = 0;
                return kXrSuccess;
            },
            [&] {
                ++waits;
                return kXrSuccess;
            });
        CHECK(ok.status == SwapchainAcquireStatus::Ready);
        CHECK(ok.index == 1 && ok.retriedPendingWait);
        CHECK(acquires == 1 && waits == 3);
        CHECK(st.Ready() && !st.PendingWait());

        const auto rOk = ReleaseSwapchainStep(st, [&] {
            ++releases;
            return kXrSuccess;
        });
        CHECK(rOk.status == SwapchainReleaseStatus::Released);
        CHECK(releases == 1 && !st.acquired && !st.waited);
    }

    // 3. Fatal wait error is distinguished from timeout and never releases an unwaited image.
    {
        SwapchainAcquireState st;
        int releases = 0;
        const auto fatal = AcquireSwapchainStep(
            st, 3,
            [](uint32_t& idx) {
                idx = 0;
                return kXrSuccess;
            },
            [] { return kXrErrorSessionLost; });
        CHECK(fatal.status == SwapchainAcquireStatus::WaitFailed);
        CHECK(fatal.xrResult == kXrErrorSessionLost);
        CHECK(!st.Ready() && !st.PendingWait());

        const auto r = ReleaseSwapchainStep(st, [&] {
            ++releases;
            return kXrSuccess;
        });
        CHECK(r.status == SwapchainReleaseStatus::NotWaited && releases == 0);
    }

    // 4. Duplicate acquire while already ready does not call xrAcquireSwapchainImage again.
    {
        SwapchainAcquireState st;
        int acquires = 0, waits = 0;
        AcquireSwapchainStep(
            st, 3,
            [&](uint32_t& idx) {
                ++acquires;
                idx = 2;
                return kXrSuccess;
            },
            [&] {
                ++waits;
                return kXrSuccess;
            });
        const auto dup = AcquireSwapchainStep(
            st, 3,
            [&](uint32_t& idx) {
                ++acquires;
                idx = 0;
                return kXrSuccess;
            },
            [&] {
                ++waits;
                return kXrSuccess;
            });
        CHECK(dup.status == SwapchainAcquireStatus::AlreadyReady);
        CHECK(dup.index == 2 && acquires == 1 && waits == 1);
        CHECK(st.Ready());
    }

    // 5. Release failure propagates its XrResult and clears invalidated state on call-order/session errors.
    {
        SwapchainAcquireState st;
        AcquireSwapchainStep(
            st, 3,
            [](uint32_t& idx) {
                idx = 0;
                return kXrSuccess;
            },
            [] { return kXrSuccess; });
        const auto rf = ReleaseSwapchainStep(st, [] { return kXrErrorCallOrderInvalid; });
        CHECK(rf.status == SwapchainReleaseStatus::ReleaseFailed);
        CHECK(rf.xrResult == kXrErrorCallOrderInvalid);
        CHECK(!st.Ready() && !st.acquired);
    }

    // 6. Out-of-range image index fails acquire cleanly without setting pending wait.
    {
        SwapchainAcquireState st;
        int waits = 0;
        const auto bad = AcquireSwapchainStep(
            st, 3,
            [](uint32_t& idx) {
                idx = 3;
                return kXrSuccess;
            },
            [&] {
                ++waits;
                return kXrSuccess;
            });
        CHECK(bad.status == SwapchainAcquireStatus::AcquireFailed);
        CHECK(waits == 0 && !st.acquired && !st.waited);
    }

    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("swapchain state tests passed\n");
    return 0;
}
