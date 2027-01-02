#pragma once

#include <cmath>
#include <cstdint>

#include "rc/protocol.h"

namespace rv {

// Invalid tracking during a headset transition must not invalidate the whole
// compositor submission (including the desktop layers above the VR picture).
inline bool ValidVrProjection(const rc::VrFrameMetadata& meta) {
    float norm2 = 0;
    for (float v : meta.renderPose.orientation) norm2 += v * v;
    if (!std::isfinite(norm2) || norm2 < 0.5f || norm2 > 1.5f || !std::isfinite(meta.ipd)) return false;
    for (float v : meta.renderPose.position)
        if (!std::isfinite(v)) return false;
    for (const auto& eye : meta.fovTan) {
        for (float v : eye)
            if (!std::isfinite(v)) return false;
        if (eye[0] + eye[1] <= 0 || eye[2] + eye[3] <= 0) return false;
    }
    return true;
}

struct VrFrameRecovery {
    enum class Action { None, RequestFrame, RecreateSwapchain, RestartDecoder };

    // Some runtimes keep the session running while hidden. Others simply
    // block xrWaitFrame. A single missed display is normal, including in VR.
    bool BeginDisplay(int64_t now, bool render, uint32_t generation) {
        if (!render) return false;
        const bool resumed = lastDisplay && (generation != lastGeneration || now - lastDisplay >= 250'000'000LL);
        lastGeneration = generation;
        lastDisplay = now;
        if (resumed) {
            acceptFrom = now;
            ResetProgress();
        }
        return resumed;
    }

    bool Fresh(int64_t received) const { return received >= acceptFrom; }

    void ResetProgress() {
        noPictureSince = failedSince = lastFailure = receivingSince = nextRequest = 0;
    }

    // A frame without usable tracking still proves that decoding is progressing.
    void Decoded() { receivingSince = 0; }

    // Called once per display. A decoder cannot fix a stalled swapchain, and
    // restarting either while the PC/game is silent would just add more stalls.
    Action Check(int64_t now, bool active, bool presented, bool imageFailed, int64_t lastInput) {
        if (!active || presented) {
            ResetProgress();
            return Action::None;
        }
        if (!noPictureSince) noPictureSince = now;
        if (imageFailed) {
            if (!failedSince) failedSince = now;
            lastFailure = now;
            if (now - failedSince >= 200'000'000LL && now >= nextRebuild) {
                ResetProgress();
                nextRebuild = now + 2'000'000'000LL;
                return Action::RecreateSwapchain;
            }
            return Action::None;
        }
        if (now - lastFailure > 150'000'000LL) failedSince = 0;
        if (lastInput < noPictureSince || now - lastInput > 150'000'000LL || failedSince) {
            receivingSince = 0;
        } else if (!receivingSince) {
            receivingSince = now;
        } else if (now - receivingSince >= 800'000'000LL && now >= nextRebuild) {
            ResetProgress();
            nextRebuild = now + 5'000'000'000LL;
            return Action::RestartDecoder;
        }
        if (now - noPictureSince >= 180'000'000LL && now >= nextRequest) {
            nextRequest = now + 500'000'000LL;
            return Action::RequestFrame;
        }
        return Action::None;
    }

   private:
    uint32_t lastGeneration = 0;
    int64_t lastDisplay = 0, acceptFrom = 0;
    int64_t noPictureSince = 0, failedSince = 0, lastFailure = 0, receivingSince = 0;
    int64_t nextRequest = 0, nextRebuild = 0;
};

}  // namespace rv
