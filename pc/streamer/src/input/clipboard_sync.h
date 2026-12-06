// Pure loop-prevention state machine for clipboard synchronization. Kept header-only so host
// tests can verify change detection and echo suppression without touching OS clipboards.
#pragma once

#include <cstdint>
#include <string>

#include "rc/protocol.h"

namespace rcs {

struct ClipboardSyncState {
    uint64_t lastSeq = 0;
    bool initialized = false;
    std::string lastSyncedText;

    // Captures the clipboard that was already on the machine when the session started so it is not
    // pushed unasked.
    void Init(uint64_t seq, const std::string& currentText) {
        lastSeq = seq;
        initialized = true;
        if (!currentText.empty() && currentText.size() <= rc::kMaxClipboardBytes) lastSyncedText = currentText;
    }

    // Evaluates a local poll. Returns true and populates `outText` when new local text should be
    // sent to the headset.
    bool OnLocalPoll(uint64_t seq, bool hasText, const std::string& currentText, std::string& outText) {
        if (!initialized) {
            Init(seq, hasText ? currentText : std::string());
            return false;
        }
        if (seq == lastSeq) return false;
        lastSeq = seq;
        if (!hasText || currentText.empty() || currentText.size() > rc::kMaxClipboardBytes ||
            currentText == lastSyncedText)
            return false;
        lastSyncedText = currentText;
        outText = currentText;
        return true;
    }

    // Evaluates text received from the headset. Returns true when it should be written locally.
    bool OnRemoteText(const std::string& text) {
        if (text.empty() || text.size() > rc::kMaxClipboardBytes || text == lastSyncedText) return false;
        lastSyncedText = text;
        return true;
    }

    // Records the OS sequence number produced by our own WriteText so the next poll ignores it.
    void RecordLocalSeq(uint64_t seqAfterWrite) { lastSeq = seqAfterWrite; }
};

}  // namespace rcs
