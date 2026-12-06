// Cross-platform plain-text clipboard access for Windows <-> macOS sync.
#pragma once

#include <cstdint>
#include <string>

#include "rc/protocol.h"

namespace rcs::clipboard {

inline constexpr size_t kMaxBytes = rc::kMaxClipboardBytes;

// Monotonic change counter for the OS clipboard (GetClipboardSequenceNumber on Windows,
// NSPasteboard changeCount on macOS).
uint64_t SequenceNumber();

// Reads UTF-8 text from the clipboard when plain text is available and fits within kMaxBytes.
bool ReadText(std::string& out);

// Writes UTF-8 text to the clipboard when non-empty and within kMaxBytes.
bool WriteText(const std::string& utf8);

}  // namespace rcs::clipboard
