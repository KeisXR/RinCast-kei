#include "input/clipboard.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <cwchar>

#include "rc/platform.h"
#include "util.h"

namespace rcs::clipboard {

namespace {

bool OpenClipboardWithRetry() {
    for (int i = 0; i < 3; ++i) {
        if (OpenClipboard(nullptr)) return true;
        rc::SleepMs(5);
    }
    return false;
}

}  // namespace

uint64_t SequenceNumber() { return uint64_t(GetClipboardSequenceNumber()); }

bool ReadText(std::string& out) {
    out.clear();
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return false;
    if (!OpenClipboardWithRetry()) return false;

    bool ok = false;
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle) {
        const SIZE_T bytes = GlobalSize(handle);
        if (bytes >= sizeof(wchar_t)) {
            if (const auto* text = static_cast<const wchar_t*>(GlobalLock(handle))) {
                const size_t maxChars = bytes / sizeof(wchar_t);
                const size_t len = wcsnlen(text, maxChars);
                std::string utf8 = Narrow(std::wstring(text, len));
                GlobalUnlock(handle);
                if (!utf8.empty() && utf8.size() <= kMaxBytes) {
                    out = std::move(utf8);
                    ok = true;
                }
            }
        }
    }
    CloseClipboard();
    return ok;
}

bool WriteText(const std::string& utf8) {
    if (utf8.empty() || utf8.size() > kMaxBytes) return false;
    const std::wstring wide = Widen(utf8);
    if (wide.empty()) return false;
    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) return false;
    void* dst = GlobalLock(mem);
    if (!dst) {
        GlobalFree(mem);
        return false;
    }
    std::memcpy(dst, wide.c_str(), bytes);
    GlobalUnlock(mem);

    if (!OpenClipboardWithRetry()) {
        GlobalFree(mem);
        return false;
    }
    bool ok = false;
    if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, mem)) {
        ok = true;
        mem = nullptr;  // owned by the system once SetClipboardData succeeds
    }
    CloseClipboard();
    if (mem) GlobalFree(mem);
    return ok;
}

}  // namespace rcs::clipboard
