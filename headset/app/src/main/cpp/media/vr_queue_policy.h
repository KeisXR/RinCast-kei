#pragma once

#include <cstddef>
#include <cstdint>

namespace rv {

// At 144 Hz seven frames arrive in 49 ms, sometimes before MediaCodec has
// even started. Preserve the first keyframe's prediction chain during that
// short startup burst. Keep the usual low bound once playback is underway.
inline bool InputQueueFull(size_t queued, bool keyframe, int64_t receivedNs, int64_t startupUntilNs) {
    if (queued < 7) return false;
    return keyframe || receivedNs >= startupUntilNs || queued >= 20;
}

// Returns the maximum number of held decoder output buffers remaining so total queued pictures
// (held buffers + 1 live image currently in AImageReader if not stale) stay within `keepTotal`.
inline size_t MaxHeldForTotal(size_t keepTotal, int64_t inReaderSinceNs, int64_t nowNs,
                              int64_t readerStaleNs = 100'000'000LL) {
    const size_t inReader = (inReaderSinceNs > 0 && nowNs - inReaderSinceNs <= readerStaleNs) ? 1 : 0;
    return keepTotal > inReader ? keepTotal - inReader : 0;
}

// Tracks persistent decoded-frame queueing above `target` across a sliding latch window so
// single jitter dips back to `target` do not reset catch-up detection indefinitely.
struct VrQueueCatchUpWindow {
    static constexpr int64_t kWindowNs = 150'000'000LL;
    static constexpr int64_t kMaxWindowNs = 250'000'000LL;
    static constexpr int kMinLatches = 6;

    int64_t startNs = 0;
    int latches = 0;
    int over = 0;

    void Reset() {
        startNs = 0;
        latches = 0;
        over = 0;
    }

    // Updates window state for the current Latch() and returns true when excess buffers should
    // be trimmed down to `target`.
    bool Update(int64_t nowNs, size_t waiting, size_t target, bool catchUpAllowed) {
        if (!catchUpAllowed) {
            Reset();
            return false;
        }
        if (startNs == 0) {
            if (waiting <= target) return false;
            startNs = nowNs;
            latches = 1;
            over = 1;
            return false;
        }
        latches++;
        if (waiting > target) over++;
        const int64_t elapsed = nowNs - startNs;
        if (elapsed < kWindowNs) return false;
        const bool persistent = latches >= kMinLatches && over * 20 >= latches * 11;
        if (persistent && waiting > target) {
            Reset();
            return true;
        }
        if (!persistent || elapsed >= kMaxWindowNs) Reset();
        return false;
    }
};

}  // namespace rv
