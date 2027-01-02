// OpenXR swapchain acquire/wait/release state machine.
//
// Per OpenXR specification (rendering chapter, xrAcquireSwapchainImage /
// xrWaitSwapchainImage / xrReleaseSwapchainImage):
// - An image acquired by xrAcquireSwapchainImage must be waited on with a
//   successful xrWaitSwapchainImage (XR_SUCCESS) before it may be rendered into
//   or released via xrReleaseSwapchainImage.
// - If xrWaitSwapchainImage returns XR_TIMEOUT_EXPIRED, the image remains
//   acquired (NOT ready to render and NOT releasable). Calling
//   xrReleaseSwapchainImage after a timeout returns XR_ERROR_CALL_ORDER_INVALID
//   and leaves the swapchain permanently stuck on subsequent acquires.
// - On the next attempt, keep the acquired index and retry xrWaitSwapchainImage
//   without calling xrAcquireSwapchainImage again.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rv {

// OpenXR XrResult values needed without requiring OpenXR headers in host unit tests.
inline constexpr int32_t kXrSuccess = 0;
inline constexpr int32_t kXrTimeoutExpired = 1;
inline constexpr int32_t kXrErrorHandleInvalid = -12;
inline constexpr int32_t kXrErrorInstanceLost = -13;
inline constexpr int32_t kXrErrorSessionLost = -17;
inline constexpr int32_t kXrErrorCallOrderInvalid = -37;

struct SwapchainAcquireState {
    uint32_t acquiredIndex = 0;
    bool acquired = false;  // xrAcquireSwapchainImage succeeded; image is owned by app
    bool waited = false;    // xrWaitSwapchainImage returned XR_SUCCESS; safe to render & release

    bool Ready() const { return acquired && waited; }
    bool PendingWait() const { return acquired && !waited; }
    void Reset() {
        acquiredIndex = 0;
        acquired = false;
        waited = false;
    }
};

enum class SwapchainAcquireStatus {
    Ready,          // Image is acquired and waited; safe to render into acquiredIndex
    AlreadyReady,   // Already acquired and waited (must be released before acquiring again)
    AcquireFailed,  // xrAcquireSwapchainImage failed or returned an out-of-range index
    WaitTimedOut,   // xrWaitSwapchainImage returned XR_TIMEOUT_EXPIRED; index stays pending wait
    WaitFailed,     // xrWaitSwapchainImage returned a fatal error (distinguished from timeout)
};

struct SwapchainAcquireOutcome {
    SwapchainAcquireStatus status = SwapchainAcquireStatus::AcquireFailed;
    int32_t xrResult = kXrSuccess;
    uint32_t index = 0;
    bool retriedPendingWait = false;
};

enum class SwapchainReleaseStatus {
    NotWaited,      // Nothing waited (idle or still pending wait): xrReleaseSwapchainImage not called
    Released,       // xrReleaseSwapchainImage succeeded
    ReleaseFailed,  // xrReleaseSwapchainImage failed
};

struct SwapchainReleaseOutcome {
    SwapchainReleaseStatus status = SwapchainReleaseStatus::NotWaited;
    int32_t xrResult = kXrSuccess;
};

inline bool IsSwapchainStateInvalidatingError(int32_t result) {
    return result == kXrErrorCallOrderInvalid || result == kXrErrorHandleInvalid ||
           result == kXrErrorSessionLost || result == kXrErrorInstanceLost;
}

template <typename AcquireFn, typename WaitFn>
SwapchainAcquireOutcome AcquireSwapchainStep(SwapchainAcquireState& state, size_t imageCount, AcquireFn&& acquireFn,
                                             WaitFn&& waitFn) {
    if (imageCount == 0) return {SwapchainAcquireStatus::AcquireFailed, kXrErrorHandleInvalid, 0, false};
    if (state.Ready()) {
        return {SwapchainAcquireStatus::AlreadyReady, kXrErrorCallOrderInvalid, state.acquiredIndex, false};
    }

    const bool retrying = state.PendingWait();
    if (!retrying) {
        uint32_t index = 0;
        const int32_t ar = acquireFn(index);
        if (ar < 0 || size_t(index) >= imageCount) {
            return {SwapchainAcquireStatus::AcquireFailed, ar, index, false};
        }
        state.acquired = true;
        state.waited = false;
        state.acquiredIndex = index;
    }

    const int32_t wr = waitFn();
    if (wr == kXrSuccess) {
        state.waited = true;
        return {SwapchainAcquireStatus::Ready, wr, state.acquiredIndex, retrying};
    }
    if (wr == kXrTimeoutExpired) {
        // Keep state.acquired == true and state.acquiredIndex intact so the next call
        // retries xrWaitSwapchainImage without issuing a duplicate acquire or invalid release.
        return {SwapchainAcquireStatus::WaitTimedOut, wr, state.acquiredIndex, retrying};
    }
    // Fatal wait error: do NOT call xrReleaseSwapchainImage (image was never waited on).
    if (IsSwapchainStateInvalidatingError(wr)) state.Reset();
    return {SwapchainAcquireStatus::WaitFailed, wr, state.acquiredIndex, retrying};
}

template <typename ReleaseFn>
SwapchainReleaseOutcome ReleaseSwapchainStep(SwapchainAcquireState& state, ReleaseFn&& releaseFn) {
    if (!state.Ready()) return {SwapchainReleaseStatus::NotWaited, kXrSuccess};
    const int32_t rr = releaseFn();
    if (rr >= 0) {
        state.Reset();
        return {SwapchainReleaseStatus::Released, rr};
    }
    if (IsSwapchainStateInvalidatingError(rr)) state.Reset();
    return {SwapchainReleaseStatus::ReleaseFailed, rr};
}

}  // namespace rv
